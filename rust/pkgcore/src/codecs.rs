//! The codec add-on (docs/packages/codecs.md), the part that runs without privileges: get the Debian packages of the pinned
//! list over HTTPS from snapshot.debian.org and unpack the files the list
//! names into one folder. Nothing here is trusted: the kernel checks every file again before it installs it
//! (kernel/pkg_codecs.c). A download that stopped is continued, and a package that was unpacked, or whose files are
//! installed already, is not fetched again. The second list, GStreamer's plugin, is taken when the caller asks.

use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use archive::{Kind, Reader, Source};
use meokit::fs;
use xz4rust::{XzDecoder, XzNextBlockResult};

use crate::repo::{drop_link, make_downloads, downloads, of_file, room};
use crate::hex;

#[cfg(target_arch = "x86_64")]
const LIST: &str = include_str!("../../../codecs/ffmpeg63-amd64.list");
#[cfg(target_arch = "aarch64")]
const LIST: &str = include_str!("../../../codecs/ffmpeg63-arm64.list");
#[cfg(target_arch = "x86_64")]
const GST_LIST: &str = include_str!("../../../codecs/gstlibav-amd64.list");
#[cfg(target_arch = "aarch64")]
const GST_LIST: &str = include_str!("../../../codecs/gstlibav-arm64.list");
#[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
const LIST: &str = "";
#[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
const GST_LIST: &str = "";

/// The libraries of an installed add-on (include/pkg.h).
const INSTALLED: &str = "/data/codecs/ffmpeg63/lib";

const SNAPSHOTS: &str = "https://snapshot.debian.org/archive/debian";
const CHUNK: usize = 64 * 1024;
/// The largest dictionary an xz stream may ask for: what `xz -9` uses.
const DICT_MAX: usize = 64 << 20;
/// The same for a whole xz file (open_xz): the archives of a Rust release are packed with 128 MiB.
const DICT_MAX_WHOLE: usize = 128 << 20;

/// A Debian package of a pinned list.
pub struct Package<'a> {
    pub name: &'a str,
    pub size: u64,
    pub sha256: &'a str,
    /// Its place in the archive, below the snapshot.
    pub pool: &'a str,
}

impl Package<'_> {
    /// Is the file at `path` this package?
    pub fn is_at(&self, path: &str) -> bool {
        is(path, self.size, self.sha256)
    }
}

struct File<'a> {
    /// The name it is installed under: the one the loader asks for.
    name: &'a str,
    size: u64,
    sha256: &'a str,
    package: &'a str,
    /// Where it is inside that package.
    path: &'a str,
}

fn lines(gst: bool, kind: &'static str) -> impl Iterator<Item = Vec<&'static str>> {
    LIST.lines().chain(if gst { GST_LIST } else { "" }.lines()).map(|l| l.split(' ').collect::<Vec<_>>()).filter(move |w| w[0] == kind)
}

fn packages(gst: bool) -> Vec<Package<'static>> {
    lines(gst, "package")
        .filter(|w| w.len() == 6)
        .map(|w| Package { name: w[1], size: w[3].parse().unwrap_or(0), sha256: w[4], pool: w[5] })
        .collect()
}

fn files(gst: bool) -> Vec<File<'static>> {
    lines(gst, "file")
        .filter(|w| w.len() == 6)
        .map(|w| File { name: w[1], size: w[2].parse().unwrap_or(0), sha256: w[3], package: w[4], path: w[5] })
        .collect()
}

fn folder() -> String {
    format!("{}/codecs", downloads())
}

/// Where the files wait for the kernel.
fn stage() -> String {
    format!("{}/stage", folder())
}

fn is(path: &str, size: u64, sha256: &str) -> bool {
    of_file(path).is_ok_and(|(sum, n)| n == size && hex(&sum) == sha256)
}

/// Bytes of a file, one after the other, from `at` for `left` bytes: a member of the .deb.
struct Member {
    file: fs::File,
    left: u64,
}

/// The unpacked bytes of an xz member, as a stream the tar reader takes.
pub struct Unxz {
    from: Member,
    decoder: Box<XzDecoder<'static>>,
    input: Vec<u8>,
    at: usize,
    end: usize,
    done: bool,
}

impl Source for Unxz {
    fn read_at(&mut self, _pos: u64, out: &mut [u8]) -> archive::Result<usize> {
        let damaged = archive::Error::Damaged("xz");
        while !self.done && !out.is_empty() {
            if self.at == self.end && self.from.left > 0 {
                let want = self.input.len().min(self.from.left as usize);
                let n = self.from.file.read(&mut self.input[..want]).map_err(|_| damaged.clone())?;
                if n == 0 {
                    return Err(damaged);
                }
                self.from.left -= n as u64;
                (self.at, self.end) = (0, n);
            }
            let (used, made) = match self.decoder.decode(&self.input[self.at..self.end], out) {
                Ok(XzNextBlockResult::NeedMoreData(used, made)) => (used, made),
                Ok(XzNextBlockResult::EndOfStream(used, made)) => {
                    self.done = true;
                    (used, made)
                }
                Err(_) => return Err(damaged),
            };
            self.at += used;
            if made > 0 {
                return Ok(made);
            }
            if used == 0 && !self.done && self.at == self.end && self.from.left == 0 {
                return Err(damaged);
            }
        }
        Ok(0)
    }

    fn size(&self) -> Option<u64> {
        None
    }
}

/// Where data.tar.xz starts in the .deb at `path` (an ar archive) and how long it is.
fn data_member(path: &str) -> Option<Member> {
    let mut file = fs::File::open(path, fs::Mode::Read).ok()?;
    let mut head = [0u8; 60];
    file.read(&mut head[..8]).ok().filter(|&n| n == 8)?;
    if &head[..8] != b"!<arch>\n" {
        return None;
    }
    let mut at = 8u64;
    loop {
        file.seek(fs::Seek::Start(at)).ok()?;
        file.read(&mut head).ok().filter(|&n| n == 60)?;
        let size: u64 = core::str::from_utf8(&head[48..58]).ok()?.trim().parse().ok()?;
        if head[..16].starts_with(b"data.tar.xz") {
            return Some(Member { file, left: size });
        }
        at += 60 + size + (size & 1);
    }
}

/// The xz file at `path`, unpacked as it is read.
pub fn open_xz(path: &str, size: u64) -> Option<Unxz> {
    Some(unxz(Member { file: fs::File::open(path, fs::Mode::Read).ok()?, left: size }, DICT_MAX_WHOLE))
}

/// The data.tar of the .deb at `path`, unpacked as it is read.
pub fn open_data(path: &str) -> Option<Unxz> {
    Some(unxz(data_member(path)?, DICT_MAX))
}

fn unxz(from: Member, dict_max: usize) -> Unxz {
    Unxz {
        from,
        decoder: Box::new(XzDecoder::with_alloc_dict_size(1 << 20, dict_max)),
        input: alloc::vec![0; CHUNK],
        at: 0,
        end: 0,
        done: false,
    }
}

/// Unpack the files the list names for `package` from the .deb at `path` into the stage.
fn unpack(path: &str, package: &str, wanted: &[File]) -> Result<(), String> {
    let damaged = || format!("{package}: the package is damaged");
    let source = open_data(path).ok_or_else(damaged)?;
    let mut tar = Reader::open(Box::new(source), "data.tar").map_err(|_| damaged())?;
    let mut found = 0;
    let mut buf = alloc::vec![0u8; CHUNK];
    let count = wanted.iter().filter(|f| f.package == package).count();
    while found < count {
        let Some(entry) = tar.next_entry().map_err(|_| damaged())? else { break };
        let name = entry.name.trim_start_matches("./").trim_start_matches('/');
        let Some(file) = wanted.iter().find(|f| f.package == package && f.path == name) else { continue };
        if entry.kind != Kind::File {
            return Err(damaged());
        }
        let out_path = format!("{}/{}", stage(), file.name);
        let mut out = fs::File::open(&out_path, fs::Mode::Write).map_err(|_| String::from("cannot write to the disk"))?;
        loop {
            let n = tar.read(&mut buf).map_err(|_| damaged())?;
            if n == 0 {
                break;
            }
            out.write_all(&buf[..n]).map_err(|_| String::from("cannot write to the disk"))?;
        }
        found += 1;
    }
    if found == count { Ok(()) } else { Err(damaged()) }
}

/// Where `package` of the Debian snapshot is.
pub fn snapshot_url(snapshot: &str, package: &Package) -> String {
    // "+" is the one character of these names a server may read as something else
    format!("{SNAPSHOTS}/{snapshot}/{}", package.pool.replace('+', "%2b"))
}

/// Download `package` from `url` to `to`, continuing what is there. `progress` gets the bytes of this package.
pub fn download(url: &str, package: &Package, to: &str, progress: &mut dyn FnMut(u64) -> bool) -> Result<(), String> {
    let part = format!("{to}.part");
    drop_link(&part);
    let client = c3https::Client::new();
    client
        .download(&c3https::Request::get(url), &part, true, &mut |d| progress(d.done.min(package.size)))
        .map_err(|e| format!("{e}"))?;
    fs::rename(&part, to).map_err(|_| String::from("cannot keep the download"))
}

/// Is the file ready for the kernel: unpacked into the stage, or installed already (the kernel takes it from there)?
fn have(file: &File) -> bool {
    let staged = format!("{}/{}", stage(), file.name);
    if is(&format!("{INSTALLED}/{}", file.name), file.size, file.sha256) {
        let _ = fs::remove(&staged); // what a stopped run left would be taken first
        return true;
    }
    is(&staged, file.size, file.sha256)
}

/// Make the folder of checked files ready for the kernel. `gst`: with GStreamer's plugin.
/// `progress(done, total)` counts bytes to download.
pub fn fetch(gst: bool, progress: &mut dyn FnMut(u64, u64) -> bool) -> Result<String, String> {
    let (mut packages, files) = (packages(gst), files(gst));
    let snapshot = lines(false, "snapshot").next().and_then(|w| w.get(1).copied()).unwrap_or("");
    if packages.is_empty() || files.is_empty() {
        return Err(String::from("not offered for this computer"));
    }
    make_downloads();
    let _ = fs::create_dir(&folder());
    let _ = fs::create_dir(&stage());
    let installed: u64 = files.iter().map(|f| f.size).sum();
    packages.retain(|p| !files.iter().filter(|f| f.package == p.name).all(have));
    let total: u64 = packages.iter().map(|p| p.size).sum();
    // the staged files, the installed copy and one package at a time
    room(2 * installed + packages.iter().map(|p| p.size).max().unwrap_or(0))?;
    let mut done = 0;
    for p in &packages {
        let kept = format!("{}/{}.deb", folder(), p.sha256);
        if !p.is_at(&kept) {
            download(&snapshot_url(snapshot, p), p, &kept, &mut |n| progress(done + n, total))?;
        }
        if !p.is_at(&kept) {
            let _ = fs::remove(&kept);
            return Err(format!("{}: not the file the list names", p.name));
        }
        unpack(&kept, p.name, &files)?;
        let _ = fs::remove(&kept);
        done += p.size;
        progress(done, total);
    }
    Ok(stage())
}

/// Delete what was downloaded and unpacked: after an install, or to give the disk space back.
pub fn clean() {
    for dir in [stage(), folder()] {
        for e in fs::read_dir(&dir).unwrap_or_default() {
            let _ = fs::remove(&format!("{dir}/{}", e.name));
        }
        let _ = fs::remove(&dir);
    }
}
