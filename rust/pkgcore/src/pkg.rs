//! Installed apps (signed `.c3pkg` packages, docs/packages/packages.md): list, verify, install and remove.
//! Thin bindings to the C library for apps (user/lib/pkg.c), which asks the kernel: every check on a package
//! is made there, by the one installer (kernel/pkg.c). Installing and removing need the "system" permission,
//! and root or an administrator's approval (crate::admin).

use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int, c_uint, CStr};
use crate::{admin, text, z};
use meokit::{appicon, fs, sys};

const E_NEEDED: c_int = -27;          // PKG_E_NEEDED
const VERIFY_ONLY: u32 = 2; // install: check everything, write nothing
pub const PURGE: u32 = 4; // remove: also delete the app's data in every user's home
const BACKGROUND: u32 = 8; // install: return at once, a kernel task does the work

const JOB_RUNNING: u32 = 1;
const JOB_DONE: u32 = 2;

/// `struct pkg_info` of include/pkg.h.
#[repr(C)]
struct RawInfo {
    id: [u8; 32],
    name: [u8; 32],
    version: [u8; 16],
    glyph: [u8; 16],
    key: [u8; 17],
    icon: u8,
    vendor: u8,
    library: u8,
    vcode: u32,
    color: u32,
    size: u32,
}

/// `struct pkg_plan` of include/pkg.h.
#[repr(C)]
struct RawPlan {
    app: RawInfo,
    lib: RawInfo,
    need: u64,
    free: u64,
}

/// `struct pkg_progress` of include/pkg.h.
#[repr(C)]
struct RawProgress {
    state: u32,
    done: u32,
    total: u32,
    err: c_int,
    info: RawInfo,
}

extern "C" {
    fn pkg_progress(out: *mut RawProgress, icon: *mut u8);
    fn pkg_plan(path: *const c_char, out: *mut RawPlan) -> c_int;
    fn pkg_source(id: *const c_char, repo: *mut u8) -> c_int;
    fn pkg_file_system_target(path: *const c_char, target: *mut u8) -> bool;
    fn pkg_local_remove_target(id: *const c_char, flags: c_uint, target: *mut u8) -> bool;
    fn pkg_file_local_target(path: *const c_char, target: *mut u8, digest: *mut u8) -> bool;
    fn pkg_needed_by(path: *const c_char, ids: *mut [u8; 32], max: c_int) -> c_int;
    fn pkg_codecs_state(out: *mut RawCodecs) -> c_int;
    fn pkg_codecs_begin() -> c_int;
    fn pkg_codecs_commit(folder: *const c_char) -> c_int;
    fn pkg_codecs_remove() -> c_int;
    fn pkg_users(id: *const c_char, ids: *mut [u8; 32], max: c_int) -> c_int;
    fn pkg_list(index: c_int, out: *mut RawInfo) -> c_int;
    fn pkg_info(id: *const c_char, out: *mut RawInfo) -> c_int;
    fn pkg_install(path: *const c_char, flags: c_uint, out: *mut RawInfo, icon: *mut u8) -> c_int;
    fn pkg_remove(id: *const c_char, flags: c_uint) -> c_int;
    fn pkg_icon(id: *const c_char, icon: *mut u8) -> c_int;
    fn pkg_generation() -> u32;
    fn pkg_strerror(err: c_int) -> *const c_char;
}

#[derive(Clone)]
pub struct Info {
    pub id: String,
    pub name: String,
    pub version: String,
    /// The version as one number: the newer of two versions has the larger one.
    pub vcode: u32,
    /// Bytes of the app's files.
    pub size: u32,
    /// Signed with a key of the OS vendor (the kernel's word, after it checked the signature).
    pub vendor: bool,
    /// A shared library: apps need it, nothing of it is started.
    pub library: bool,
    /// The app's icon (`appicon::draw` takes it), if it has one.
    pub icon: Option<Vec<u8>>,
}

fn from_raw(r: &RawInfo, icon: Option<Vec<u8>>) -> Info {
    Info { id: text(&r.id), name: text(&r.name), version: text(&r.version), vcode: r.vcode, size: r.size, vendor: r.vendor != 0, library: r.library != 0, icon }
}

/// `struct pkg_codecs` of include/pkg.h.
#[repr(C)]
struct RawCodecs {
    installed: [u8; 32],
    listed: [u8; 32],
    download: u64,
    bytes: u64,
}

/// The codec add-on: what is installed, and what this system can install.
pub struct Codecs {
    /// The version installed, or "".
    pub installed: String,
    /// The version offered, or "": none for this computer.
    pub listed: String,
    /// Bytes to download, and installed.
    pub download: u64,
    pub bytes: u64,
}

impl Codecs {
    /// Does the version offered include GStreamer's plugin? "<add-on>+<plugin>" behind the add-on's own "+<date>".
    pub fn gstreamer(&self) -> bool {
        self.listed.matches('+').count() == 2
    }
}

pub fn codecs() -> Codecs {
    let mut raw: RawCodecs = unsafe { core::mem::zeroed() };
    unsafe { pkg_codecs_state(&mut raw) };
    Codecs { installed: text(&raw.installed), listed: text(&raw.listed), download: raw.download, bytes: raw.bytes }
}

fn done(code: c_int) -> Result<(), String> {
    match code {
        0 => Ok(()),
        e => Err(error(e)),
    }
}

/// After an administrator's consent: this program may hand in the files.
pub fn codecs_begin() -> Result<(), String> {
    done(unsafe { pkg_codecs_begin() })
}

pub fn codecs_commit(folder: &str) -> Result<(), String> {
    done(unsafe { pkg_codecs_commit(z(folder).as_ptr() as *const c_char) })
}

pub fn codecs_remove() -> Result<(), String> {
    done(unsafe { pkg_codecs_remove() })
}

fn error(code: c_int) -> String {
    unsafe { CStr::from_ptr(pkg_strerror(code)) }.to_str().map(String::from).unwrap_or_default()
}

/// Changes whenever an app is installed or removed.
pub fn generation() -> u32 {
    unsafe { pkg_generation() }
}

/// The icon of an app, if it has one.
pub fn icon(id: &str) -> Option<Vec<u8>> {
    let mut icon = alloc::vec![0u8; appicon::BYTES];
    (unsafe { pkg_icon(z(id).as_ptr() as *const c_char, icon.as_mut_ptr()) } == 0).then_some(icon)
}

/// One app: a package, or a program of the system image (whose version is that of the system).
pub fn info(id: &str) -> Option<Info> {
    let mut raw: RawInfo = unsafe { core::mem::zeroed() };
    (unsafe { pkg_info(z(id).as_ptr() as *const c_char, &mut raw) } == 0).then(|| from_raw(&raw, icon(id)))
}

/// The installed version of `id` if it is older than `vcode`, so that installing `vcode` is an update.
pub fn older_version(id: &str, vcode: u32) -> Option<String> {
    let mut raw: RawInfo = unsafe { core::mem::zeroed() };
    (unsafe { pkg_info(z(id).as_ptr() as *const c_char, &mut raw) } == 0 && raw.vcode < vcode).then(|| text(&raw.version))
}

/// The installed packages with their icons, sorted by name.
pub fn list() -> Vec<Info> {
    let mut v = Vec::new();
    let mut raw: RawInfo = unsafe { core::mem::zeroed() };
    while unsafe { pkg_list(v.len() as c_int, &mut raw) } == 0 {
        let icon = if raw.icon != 0 { icon(&text(&raw.id)) } else { None };
        v.push(from_raw(&raw, icon));
    }
    v
}

fn run(path: &str, flags: u32) -> Result<(), String> {
    let path = z(path);
    match unsafe { pkg_install(path.as_ptr() as *const c_char, flags, core::ptr::null_mut(), core::ptr::null_mut()) } {
        0 => Ok(()),
        e => Err(error(e)),
    }
}

/// Start every check of an install, signature included, without writing anything. `progress` tells the result.
pub fn start_verify(path: &str) -> Result<(), String> {
    run(path, VERIFY_ONLY | BACKGROUND)
}

/// Start to verify and install a package file in the background. `progress` tells how far it is. A system app update,
/// and any package for a user who is not root, first needs an administrator's approval of this very file: it is
/// asked for here, just before.
pub fn start_install(path: &str) -> Result<(), String> {
    match system_target(path) {
        Some(target) => admin::require("update-install", &target)?,
        None => {
            if let Some(target) = local_target(path) {
                admin::require_unless_root("pkg-install", &target)?;
            }
        }
    }
    run(path, BACKGROUND)
}

/// Verify and install the package file at `path` and wait for the end: for a caller that is in a thread of its own.
/// Who is not root is asked for an administrator's approval of this very file first.
#[cfg(feature = "net")]
pub(crate) fn install(path: &str) -> Result<(), String> {
    if let Some(target) = local_target(path) {
        admin::require_unless_root("pkg-install", &target)?;
    }
    run(path, 0)
}

/// The background job: the one check or installation a large package takes long for.
pub enum Job {
    None,
    /// Bytes of the package read, and in all; `name`, `id` and `vcode` are empty and 0 until the header has been read.
    Running { name: String, id: String, vcode: u32, done: u32, total: u32 },
    /// The package, or a sentence for the user that says why it was refused.
    Done(Result<Info, String>),
}

pub fn progress() -> Job {
    let mut raw: RawProgress = unsafe { core::mem::zeroed() };
    let mut icon = alloc::vec![0u8; appicon::BYTES];
    unsafe { pkg_progress(&mut raw, icon.as_mut_ptr()) };
    match raw.state {
        JOB_RUNNING => Job::Running {
            name: text(&raw.info.name),
            id: text(&raw.info.id),
            vcode: raw.info.vcode,
            done: raw.done,
            total: raw.total,
        },
        JOB_DONE if raw.err == 0 => Job::Done(Ok(from_raw(&raw.info, (raw.info.icon != 0).then_some(icon)))),
        JOB_DONE => Job::Done(Err(error(raw.err))),
        _ => Job::None,
    }
}

/// What installing a package file takes, from its headers.
pub struct Plan {
    /// The app's name.
    pub name: String,
    /// The library that is installed along with it: its id, name and bytes.
    pub library: Option<(String, String, u32)>,
    /// Bytes of disk needed, and free.
    pub need: u64,
    pub free: u64,
}

pub fn plan(path: &str) -> Plan {
    let mut raw: RawPlan = unsafe { core::mem::zeroed() };
    unsafe { pkg_plan(z(path).as_ptr() as *const c_char, &mut raw) };
    let library = (raw.lib.id[0] != 0).then(|| (text(&raw.lib.id), text(&raw.lib.name), raw.lib.size));
    Plan { name: text(&raw.app.name), library, need: raw.need, free: raw.free }
}

/// The installer's answer for the package file at `path`, without installing it: 0, or a PKG_E_* code.
#[cfg(feature = "net")]
pub(crate) fn plan_result(path: &str) -> c_int {
    let mut raw: RawPlan = unsafe { core::mem::zeroed() };
    unsafe { pkg_plan(z(path).as_ptr() as *const c_char, &mut raw) }
}

/// For a package file that is a system app update: what an administrator has to approve before it is installed
/// (action "update-install").
fn system_target(path: &str) -> Option<String> {
    let mut target = [0u8; 128];        // PKG_TARGET_LEN
    unsafe { pkg_file_system_target(z(path).as_ptr() as *const c_char, target.as_mut_ptr()) }.then(|| text(&target))
}

/// For a package file that a user who is not root installs: what an administrator has to approve before it is
/// installed (action "pkg-install"). None for a file that would be refused anyway.
fn local_target(path: &str) -> Option<String> {
    let (mut target, mut digest) = ([0u8; 384], [0u8; 32]);    // PKG_FILE_TARGET_LEN
    let found = unsafe { pkg_file_local_target(z(path).as_ptr() as *const c_char, target.as_mut_ptr(), digest.as_mut_ptr()) };
    found.then(|| text(&target))
}

/// What an administrator has to approve before a user who is not root removes the package `id` (action
/// "pkg-remove"), with or without its data.
fn remove_target(id: &str, flags: u32) -> Option<String> {
    let mut target = [0u8; 384];    // PKG_FILE_TARGET_LEN
    let found = unsafe { pkg_local_remove_target(z(id).as_ptr() as *const c_char, flags, target.as_mut_ptr()) };
    found.then(|| text(&target))
}

/// The added repository an installed app came from: its id.
pub fn source(id: &str) -> Option<String> {
    let mut repo = [0u8; 33];
    (unsafe { pkg_source(z(id).as_ptr() as *const c_char, repo.as_mut_ptr()) } == 0).then(|| text(&repo))
}

/// How many installed apps use a library.
pub fn users(id: &str) -> usize {
    let mut ids = [[0u8; 32]; 24];
    unsafe { pkg_users(z(id).as_ptr() as *const c_char, ids.as_mut_ptr(), ids.len() as c_int) as usize }
}

/// Is this the reason "an installed app needs this library"? Then `needed_by` says which.
pub fn is_needed(why: &str) -> bool {
    why == error(E_NEEDED)
}

/// The names of the installed apps that keep the package file at `path` from being installed, because they need
/// the library as it is. Empty when that is not why it is refused.
pub fn needed_by(path: &str) -> Vec<String> {
    let mut ids = [[0u8; 32]; 24];
    let n = unsafe { pkg_needed_by(z(path).as_ptr() as *const c_char, ids.as_mut_ptr(), ids.len() as c_int) };
    ids.iter()
        .take(n.max(0) as usize)
        .map(|id| {
            let id = text(id);
            info(&id).map_or(id, |app| app.name)
        })
        .collect()
}

/// Remove an installed app; with `PURGE` also its data in every user's home.
/// Remove a package; a user who is not root first asks an administrator.
pub fn remove(id: &str, flags: u32) -> Result<(), String> {
    if sys::uid() != 0 {
        if let Some(target) = remove_target(id, flags) {
            admin::require("pkg-remove", &target)?;
        }
    }
    match unsafe { pkg_remove(z(id).as_ptr() as *const c_char, flags) } {
        0 => Ok(()),
        e => Err(error(e)),
    }
}

/// A language of the text editor (a data package, include/pkg.h): one that comes with the system image, one that is
/// installed, or both.
pub struct Language {
    pub id: String,
    pub name: String,
    /// Bytes of its files.
    pub size: u32,
    pub installed: bool,
    /// The package of the system image, to install it from; None if the image has none.
    pub file: Option<String>,
}

/// PKG_SYSTEM_DIR, PKG_LANG_DIR and PKG_LANG_PREFIX of include/pkg.h.
const SHIPPED: &str = "/system/packages";
const LANGUAGES: &str = "/data/languages";
const PREFIX: &str = "lang-";

/// Id, name and size from the header of a package of the system image. Its signature is not checked here: the file
/// is part of the image, and the installer checks it like any other before anything is installed.
fn shipped(file: &str) -> Option<Language> {
    const HEADER: usize = 128;
    const ENTRY: u32 = 112;
    const SIGNATURE: u32 = 64;
    let data = fs::read(file).ok()?;
    let head = data.get(..HEADER)?;
    let word = |at: usize| u32::from_le_bytes([head[at], head[at + 1], head[at + 2], head[at + 3]]);
    let files = u32::from(u16::from_le_bytes([head[12], head[13]]));
    let size = word(8).checked_sub(HEADER as u32 + SIGNATURE + ENTRY * files)?;
    let id = text(&head[24..56]);
    id.starts_with(PREFIX).then(|| Language {
        id,
        name: text(&head[56..88]),
        size,
        installed: false,
        file: Some(String::from(file)),
    })
}

/// Every language there is to show, sorted by name (upper and lower case alike).
pub fn languages() -> Vec<Language> {
    let mut all: Vec<Language> = fs::read_dir(SHIPPED)
        .unwrap_or_default()
        .iter()
        .filter(|e| e.name.starts_with(PREFIX)) // other packages of the image may be large
        .filter_map(|e| shipped(&fs::join(SHIPPED, &e.name)))
        .collect();
    for e in fs::read_dir(LANGUAGES).unwrap_or_default() {
        if !e.is_dir || !e.name.starts_with(PREFIX) {
            continue;
        }
        let Some(app) = info(&e.name) else { continue };
        match all.iter_mut().find(|l| l.id == app.id) {
            Some(l) => (l.name, l.size, l.installed) = (app.name, app.size, true),
            None => all.push(Language { id: app.id, name: app.name, size: app.size, installed: true, file: None }),
        }
    }
    all.sort_by_key(|l| l.name.to_lowercase());
    all
}
