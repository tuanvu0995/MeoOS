//! Package repositories (docs/packages/repositories.md), the part that runs without privileges: fetch a repository's
//! list, check it, and download what it offers. The checks of the list are lib/repo_list.c, built into the C
//! library; what the kernel trusts is decided in kernel/pkg_repo.c from the signed bytes.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int, CStr};

use crate::reader::{self, unhex, Against};
use crate::{admin, pkg, digest, hex, text, z, Sha256};
use meokit::{fs, settings, sys};

/// `REPO_LIST_MAX` of include/repo_list.h.
const LIST_MAX: usize = 256 * 1024;
/// Where a package that came over the network waits for the installer: a folder of the user who runs this.
pub fn downloads() -> String {
    match sys::uid() {
        0 => String::from("/data/downloads"),
        _ => format!("{}/.downloads", meokit::sandbox::home_dir().trim_end_matches('/')),
    }
}

/// Make the folder of downloads(). Root's is below /data, which a new system does not have yet.
pub fn make_downloads() {
    if sys::uid() == 0 {
        let _ = fs::create_dir("/data");
    }
    let _ = fs::create_dir(&downloads());
}

/// `struct pkg_repo` of include/pkg.h.
#[repr(C)]
struct RawRepo {
    id: [u8; 33],
    key: [u8; 33],
    url: [u8; 200],
    serial: u32,
}

extern "C" {
    fn repo_name_reserved(name: *const c_char) -> bool;
    fn pkg_repo_add(url: *const c_char, list: *const u8, n: usize, sig: *const u8) -> c_int;
    fn pkg_repo_update(id: *const c_char, list: *const u8, n: usize, sig: *const u8) -> c_int;
    fn pkg_repo_remove(id: *const c_char) -> c_int;
    fn pkg_repo_get(index: c_int, out: *mut RawRepo) -> c_int;
    fn pkg_repo_text(id: *const c_char, out: *mut u8, max: usize) -> c_int;
    fn pkg_install_repo(path: *const c_char, id: *const c_char, app: *const c_char, out: *mut u8) -> c_int;
    fn pkg_strerror(err: c_int) -> *const c_char;
}

fn said(p: *const c_char) -> String {
    unsafe { CStr::from_ptr(p) }.to_str().map(String::from).unwrap_or_default()
}

fn installer(r: c_int) -> Result<(), String> {
    match r {
        0 => Ok(()),
        e => Err(said(unsafe { pkg_strerror(e) })),
    }
}

/// A repository the user added.
pub struct Added {
    pub id: String,
    pub url: String,
    pub serial: u32,
}

pub fn added() -> Vec<Added> {
    let mut v = Vec::new();
    let mut raw: RawRepo = unsafe { core::mem::zeroed() };
    while unsafe { pkg_repo_get(v.len() as c_int, &mut raw) } == 0 {
        v.push(Added { id: text(&raw.id), url: text(&raw.url), serial: raw.serial });
    }
    v
}

/// One package a list offers.
#[derive(Clone, Default)]
pub struct Package {
    pub id: String,
    pub version: String,
    /// The app's name as the list gives it; "" if it gives none.
    pub title: String,
    /// The version as one number, and the ABI of a library (0 = an app).
    pub vcode: u32,
    pub abi: u16,
    /// Bytes of the file, and of its files once installed.
    pub size: u32,
    pub installed: u32,
    pub(crate) sha256: [u8; 32],
    pub(crate) file: String,
    /// The libraries it says it depends on: id and ABI.
    pub needs: Vec<(String, u16)>,
}

/// A list's text with what the reading process says it holds.
#[derive(Default)]
pub struct Listing {
    pub text: Vec<u8>,
    name: String,
    owner: String,
    pub serial: u32,
    expires: u32,
    fingerprint: String,
    key: [u8; 32],
    next: Option<[u8; 32]>,
    signers: Vec<[u8; 32]>,
    packages: Vec<Package>,
}

impl Listing {
    /// Read `data` in a process of its own (reader.rs), checked against `sig` if one is given.
    fn read(data: Vec<u8>, sig: Option<&[u8]>, against: &Against) -> Result<Listing, String> {
        let answer = reader::ask(&data, sig, against)?;
        let mut l = Listing { text: data, ..Default::default() };
        for line in answer.lines() {
            let Some((word, value)) = line.split_once(' ') else { continue };
            let mut w = value.split(' ');
            let mut next = || w.next().unwrap_or("");
            match word {
                "name" => l.name = String::from(value),
                "owner" => l.owner = String::from(value),
                "serial" => l.serial = value.parse().unwrap_or(0),
                "expires" => l.expires = value.parse().unwrap_or(0),
                "fingerprint" => l.fingerprint = String::from(value),
                "key" => l.key = unhex(value).unwrap_or_default(),
                "next" => l.next = unhex(value),
                "signer" => l.signers.extend(unhex::<32>(value)),
                "package" => {
                    let (id, version) = (String::from(next()), String::from(next()));
                    let vcode = next().parse().unwrap_or(0);
                    let abi = next().parse().unwrap_or(0);
                    let size = next().parse().unwrap_or(0);
                    let installed = next().parse().unwrap_or(0);
                    let sha256 = unhex(next()).unwrap_or_default();
                    let file = String::from(next());
                    l.packages.push(Package { id, version, title: String::new(), vcode, abi, size, installed, sha256, file, needs: Vec::new() });
                }
                "title" => {
                    if let Some(p) = l.packages.last_mut() {
                        p.title = String::from(value);
                    }
                }
                "needs" => {
                    let need = (String::from(next()), next().parse().unwrap_or(0));
                    if let Some(p) = l.packages.last_mut() {
                        p.needs.push(need);
                    }
                }
                _ => {}
            }
        }
        Ok(l)
    }

    pub fn name(&self) -> &str {
        &self.name
    }

    pub fn owner(&self) -> &str {
        &self.owner
    }

    /// What another list of this repository is checked against.
    pub(crate) fn against(&self, min_serial: u32) -> Against {
        Against { pinned: Some(self.key), next: self.next, min_serial, now: settings::now_utc() }
    }

    pub fn fingerprint(&self) -> &str {
        &self.fingerprint
    }

    /// The packages for this processor.
    pub fn packages(&self) -> &[Package] {
        &self.packages
    }

    /// Is the list past its date? Also true while the date is not known.
    pub fn expired(&self) -> bool {
        let now = settings::now_utc();
        now == 0 || now >= self.expires
    }
}

/// The list that was accepted last for an added repository.
pub fn stored(id: &str) -> Result<Listing, String> {
    let mut data = alloc::vec![0u8; LIST_MAX];
    let n = unsafe { pkg_repo_text(z(id).as_ptr() as *const c_char, data.as_mut_ptr(), data.len()) };
    if n < 0 {
        return Err(String::from("no list is stored"));
    }
    data.truncate(n as usize);
    Listing::read(data, None, &Against::default())
}

/// A file of the repository at `address`: a folder of this computer, or an https address.
pub(crate) fn fetch(address: &str, name: &str, limit: usize) -> Result<Vec<u8>, String> {
    let url = format!("{}/{name}", address.trim_end_matches('/'));
    if address.starts_with('/') {
        let data = fs::read(&url).map_err(|_| format!("cannot read {url}"))?;
        return if data.len() <= limit { Ok(data) } else { Err(format!("{name} is too large")) };
    }
    let client = c3https::Client::new();
    let mut resp = client.get(&url).map_err(|e| format!("{e}"))?;
    if resp.status != 200 {
        return Err(format!("the server answered {}", resp.status));
    }
    resp.read_to_end(limit).map_err(|e| format!("{e}"))
}

/// Fetch a repository's list and check it: against `known`, the list accepted before, or as a new one.
fn current(address: &str, known: Option<(&Listing, u32)>) -> Result<(Listing, Vec<u8>), String> {
    signed(address, &Against {
        pinned: known.map(|(l, _)| l.key),
        next: known.and_then(|(l, _)| l.next),
        min_serial: known.map_or(0, |k| k.1),
        now: settings::now_utc(),
    })
}

/// The list of the MeoOS repository at `address`, signed with the key the system was built with and not older than
/// `min_serial`. It is not one of the added repositories: nothing of it is stored.
pub(crate) fn official(address: &str, key: [u8; 32], min_serial: u32) -> Result<Listing, String> {
    let against = Against { pinned: Some(key), next: None, min_serial, now: settings::now_utc() };
    Ok(signed(address, &against)?.0)
}

/// Fetch repo.list and its signature and read it against `against`.
fn signed(address: &str, against: &Against) -> Result<(Listing, Vec<u8>), String> {
    if !address.starts_with('/') && !address.starts_with("https://") {
        return Err(String::from("an address is https://... or a folder"));
    }
    let data = fetch(address, "repo.list", LIST_MAX)?;
    let sig = fetch(address, "repo.list.sig", 64)?;
    if sig.len() != 64 {
        return Err(String::from("invalid signature"));
    }
    Ok((Listing::read(data, Some(&sig), against)?, sig))
}

/// Would the list the server has now be accepted? For the window's state column; nothing is stored.
pub fn look_at(repo: &Added) -> Result<(), String> {
    let before = stored(&repo.id)?;
    let (now, _) = current(&repo.url, Some((&before, repo.serial)))?;
    if now.signers != before.signers {
        return Err(String::from(NEW_SIGNERS));
    }
    Ok(())
}

pub const NEW_SIGNERS: &str = "new signers";
pub const KEY_CHANGED: &str = "the repository's key changed";

/// The fingerprints of the key a repository was accepted with and of the key its list is signed with now.
pub fn keys(repo: &Added) -> Result<(String, String, String), String> {
    let before = stored(&repo.id)?;
    let (now, _) = current(&repo.url, None)?;
    Ok((String::from(before.name()), before.fingerprint, now.fingerprint))
}

/// A repository that is about to be added: what the user is shown, and what `add` then stores.
pub struct New {
    pub listing: Listing,
    sig: Vec<u8>,
    address: String,
}

pub fn look_up(address: &str) -> Result<New, String> {
    let (listing, sig) = current(address, None)?;
    if unsafe { repo_name_reserved(z(listing.name()).as_ptr() as *const c_char) } {
        return Err(String::from("its name belongs to the system"));
    }
    let name = listing.name();
    if added().iter().any(|a| stored(&a.id).is_ok_and(|l| l.name().eq_ignore_ascii_case(name))) {
        return Err(String::from("a repository of that name is added already"));
    }
    Ok(New { listing, sig, address: String::from(address) })
}

/// Ask an administrator, in the system's own dialog, and add it.
pub fn add(new: &New) -> Result<(), String> {
    let target = format!("sha256:{} {} {}", hex(&digest(&new.listing.key)), new.address, new.listing.name());
    admin::require("repo-add", &target)?;
    let l = &new.listing.text;
    installer(unsafe { pkg_repo_add(z(&new.address).as_ptr() as *const c_char, l.as_ptr(), l.len(), new.sig.as_ptr()) })
}

/// Fetch the list of an added repository again and keep it if it is accepted.
pub fn update(repo: &Added) -> Result<(), String> {
    let before = stored(&repo.id)?;
    let (now, sig) = current(&repo.url, Some((&before, repo.serial)))?;
    if now.signers != before.signers {
        let target = format!("sha256:{} {} {} {}", hex(&digest(&now.signers.concat())), repo.id, repo.url, before.name());
        admin::ask("repo-signers", &target)
            .map_err(|_| String::from("its signers changed, and no administrator approved them"))?;
    }
    let l = &now.text;
    installer(unsafe { pkg_repo_update(z(&repo.id).as_ptr() as *const c_char, l.as_ptr(), l.len(), sig.as_ptr()) })
}

pub fn remove(repo: &Added) -> Result<(), String> {
    let list = stored(&repo.id)?;
    let target = format!("sha256:{} {} {}", hex(&digest(&list.key)), repo.url, list.name());
    admin::require("repo-remove", &target)?;
    installer(unsafe { pkg_repo_remove(z(&repo.id).as_ptr() as *const c_char) })
}

/// The SHA-256 and length of a file, read in pieces.
pub(crate) fn of_file(path: &str) -> Result<([u8; 32], u64), String> {
    let mut file = fs::File::open(path, fs::Mode::Read).map_err(|_| format!("cannot read {path}"))?;
    let mut s = Sha256::new();
    let mut buf = alloc::vec![0u8; 64 * 1024];
    let mut total = 0u64;
    loop {
        let n = file.read(&mut buf).map_err(|_| format!("cannot read {path}"))?;
        if n == 0 {
            break;
        }
        total += n as u64;
        s.add(&buf[..n]);
    }
    Ok((s.end(), total))
}

/// PKG_E_DEPENDENCY of include/pkg.h.
const MISSING_LIBRARY: c_int = -26;

fn megabytes(n: u64) -> u64 {
    n.div_ceil(1 << 20)
}

/// What the file system's own records and the installer's margin take of the free space it reports.
const SPARE: u64 = 8 << 20;

/// Is there room for `need` more bytes on the disk?
pub fn room(need: u64) -> Result<(), String> {
    // the figure is that of the last commit: commit first
    let mark = format!("{}/.sync", downloads());
    if let Ok(mut file) = fs::File::open(&mark, fs::Mode::Write) {
        let _ = file.sync();
    }
    let _ = fs::remove(&mark);
    let need = need + SPARE;
    let (total, used) = fs::disk_usage().ok_or_else(|| String::from("cannot tell how much disk is free"))?;
    let free = total.saturating_sub(used);
    if need <= free {
        return Ok(());
    }
    Err(format!("it needs {} MB of free disk space, {} MB are free", megabytes(need), megabytes(free)))
}

/// Where the file of package `p` of the repository at `address` is once it is on this computer: in the
/// repository's folder, or downloaded as `name`. A download that stopped is continued the next time.
pub(crate) fn bring(address: &str, p: &Package, name: &str,
                    progress: &mut dyn FnMut(u64, u64) -> bool) -> Result<String, String> {
    let url = format!("{}/{}", address.trim_end_matches('/'), p.file);
    if address.starts_with('/') {
        return Ok(url); // on this computer already: installed from where it is, without a second copy
    }
    let folder = downloads();
    let _ = fs::create_dir(&folder);
    let path = format!("{folder}/{name}");
    // named after the file's hash: what is left of another version is never continued
    let part = format!("{folder}/{}-{}.part", p.id, hex(&p.sha256[..6]));
    let size = u64::from(p.size);
    drop_link(&part);
    let have = fs::metadata(&part).map_or(0, |m| m.size.min(size));
    room(size - have + u64::from(p.installed))?;
    let client = c3https::Client::new();
    let mut over = false;
    let got = client.download(&c3https::Request::get(&url), &part, true, &mut |d| {
        over = d.done > size; // never more than the list says
        !over && progress(d.done, size)
    });
    if over {
        let _ = fs::remove(&part);
        return Err(String::from("the server sends more than the list says"));
    }
    got.map_err(|e| format!("the download stopped: {e}"))?;
    let _ = fs::remove(&path);
    fs::rename(&part, &path).map_err(|_| String::from("cannot keep the download"))?;
    Ok(path)
}

/// A part of a download is only ever a file of its own: a symbolic link at its name is removed, never continued
/// through (c3https follows one, as a save does).
pub(crate) fn drop_link(part: &str) {
    if fs::metadata(part).is_ok_and(|m| m.is_link) {
        let _ = fs::remove(part);
    }
}

/// Is the file the one the list names? A downloaded one that is not is deleted.
pub(crate) fn checked(path: &str, p: &Package) -> Result<(), String> {
    let (sha, n) = of_file(path)?;
    if n == u64::from(p.size) && sha == p.sha256 {
        return Ok(());
    }
    if path.starts_with(&downloads()) {
        let _ = fs::remove(path);
    }
    Err(String::from("the file is not the one the list names"))
}

/// Would the installer find the libraries the package file at `path` needs?
fn lacks_library(path: &str) -> bool {
    pkg::plan_result(path) == MISSING_LIBRARY
}

/// The libraries `p` says it needs, from the repositories that offer them (its own first), put where the installer
/// looks: beside the app's file. Only the vendor's libraries pass the installer.
fn bring_libraries(repo: &Added, p: &Package, progress: &mut dyn FnMut(u64, u64) -> bool,
                   brought: &mut Vec<String>) -> Result<(), String> {
    let mut repos = alloc::vec![Added { id: repo.id.clone(), url: repo.url.clone(), serial: repo.serial }];
    repos.extend(added().into_iter().filter(|a| a.id != repo.id));
    for (lib, _abi) in &p.needs {
        for r in &repos {
            let Ok(listing) = stored(&r.id) else { continue };
            if listing.expired() {
                continue;
            }
            let Some(found) = listing.packages().iter().find(|q| &q.id == lib) else { continue };
            // the installer takes <id>.c3pkg beside the app's file: a repository in a folder has it there already
            if !r.url.starts_with('/') {
                let path = bring(&r.url, found, &format!("{}.c3pkg", found.id), progress)?;
                checked(&path, found)?;
                brought.push(path);
            }
            break;
        }
    }
    Ok(())
}

/// Download (or take from the folder) a package of a stored list, check it against the list and install it, with
/// the libraries it needs. `progress(done, total)` returns false to stop.
pub fn install(repo: &Added, id: &str, progress: &mut dyn FnMut(u64, u64) -> bool) -> Result<(), String> {
    let listing = stored(&repo.id)?;
    if listing.expired() {
        return Err(String::from("the repository's list has expired: update it"));
    }
    // a key that changed stops installs and updates, until the repository is removed and added again
    if look_at(repo).is_err_and(|why| why == KEY_CHANGED) {
        return Err(String::from(KEY_CHANGED));
    }
    let p = listing.packages().iter().find(|p| p.id == id).ok_or_else(|| String::from("not offered"))?;
    let path = bring(&repo.url, p, &format!("{}.c3pkg", p.id), progress)?;
    let mut brought = Vec::new();
    if path.starts_with(&downloads()) {
        brought.push(path.clone());
    }
    let result = checked(&path, p).and_then(|()| {
        if !p.needs.is_empty() && lacks_library(&path) {
            bring_libraries(repo, p, progress, &mut brought)?;
        }
        // who is not root asks an administrator, in the system's own window, for this app from this repository
        let plan = pkg::plan(&path);
        let library = plan.library.map_or(String::from("-"), |(id, _, _)| id);
        let name = plan.name;
        let target = format!("sha256:{} {} {} {} {} {}", hex(&digest(&listing.key)), p.id, p.vcode, library,
                             repo.url, name);
        admin::require_unless_root("repo-install", &target)?;
        installer(unsafe {
            pkg_install_repo(z(&path).as_ptr() as *const c_char, z(&repo.id).as_ptr() as *const c_char,
                             z(&p.id).as_ptr() as *const c_char, core::ptr::null_mut())
        })
    });
    for file in brought {
        let _ = fs::remove(&file);
    }
    result
}
