//! System updates (docs/system/updates.md): the A/B slot state, and installing a signed update image from the folder
//! `FOLDER`. Everything goes through the kernel's update interface (include/update.h); an installation runs in a
//! kernel task, so a program only polls its progress and never waits for it.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int};

use crate::{admin, digest, text, z};
use meokit::fs;

/// `struct update_info` of include/update.h.
#[repr(C)]
struct RawInfo {
    supported: u8,
    ab_disk: u8,
    slot: u8,
    trial: u8,
    tries: u8,
    pending: u8,
    test_key: u8,
    other_status: u8,
    last_result: u8,
    damaged: u8,
    reserved: [u8; 2],
    version: u32,
    other_version: u32,
    last_version: u32,
    name: [u8; 32],
    last_text: [u8; 160],
    other_name: [u8; 32],
}

/// `struct update_progress` of include/update.h.
#[repr(C)]
struct RawProgress {
    state: u8,
    percent: u8,
    reserved: [u8; 2],
    text: [u8; 96],
}

extern "C" {
    fn update_get_info(out: *mut RawInfo) -> c_int;
    fn update_apply_start(path: *const c_char) -> c_int;
    fn update_get_progress(out: *mut RawProgress);
    fn update_restart() -> c_int;
}

// Values of include/update.h (UPDATE_*, UPDATE_LAST_*, VE_*) and include/ab.h (AB_NONE, AB_IMG_HDR)
const VERIFYING: u8 = 1;
const CHECKING: u8 = 3;
const DONE: u8 = 4;
const FAILED: u8 = 5;
const LAST_ROLLED_BACK: u8 = 3;
const LAST_REJECTED: u8 = 4;
const SLOT_NONE: u8 = 0xFF;
const VE_ACCES: c_int = -13;
const VE_EXIST: c_int = -17;
const EPERM: c_int = -1;
const HEADER_LEN: usize = 4096;

/// Where update images wait to be installed.
pub const FOLDER: &str = "/var/upd";

/// How the last installation ended, as the loader saw it.
#[derive(Clone, Copy, PartialEq)]
pub enum Last {
    Fine,
    RolledBack,
    Rejected,
}

/// The state of the system's slots.
#[derive(Clone, Default)]
pub struct Info {
    /// This system can be updated (it was started from an A/B disk).
    pub supported: bool,
    /// 'A' or 'B', the slot that runs.
    pub slot: Option<char>,
    pub trial: bool,
    /// The other slot holds an installed system that starts at the next restart.
    pub pending: bool,
    pub damaged: bool,
    pub last: Option<Last>,
    pub name: String,
    /// The system of the other slot, "" if none: its name, or its version.
    pub other: String,
}

fn slot(s: u8) -> Option<char> {
    match s {
        0 => Some('A'),
        1 => Some('B'),
        _ => None,
    }
}

/// A version number as text, as lib/ab.c writes it: "major.minor.patch", or the plain number below 1024.
fn version_text(v: u32) -> String {
    if v < 1024 {
        format!("{v}")
    } else {
        format!("{}.{}.{}", v >> 20, (v >> 10) & 1023, v & 1023)
    }
}

pub fn info() -> Info {
    // SAFETY: RawInfo is plain bytes and integers, for which all zeros is a value; the kernel fills it.
    let mut i: RawInfo = unsafe { core::mem::zeroed() };
    if unsafe { update_get_info(&mut i) } < 0 || i.supported == 0 {
        return Info::default();
    }
    let other = match (i.other_version, text(&i.other_name)) {
        (0, _) => String::new(),
        (v, name) if name.is_empty() => format!("version {}", version_text(v)),
        (_, name) => name,
    };
    Info {
        supported: true,
        slot: slot(i.slot),
        trial: i.trial != 0,
        // on a trial boot the kernel's pending slot is the running one: nothing waits for a restart then
        pending: i.pending != SLOT_NONE && i.pending != i.slot,
        damaged: i.damaged != 0,
        last: match i.last_result {
            LAST_ROLLED_BACK => Some(Last::RolledBack),
            r if r >= LAST_REJECTED => Some(Last::Rejected),
            _ => Some(Last::Fine),
        },
        name: text(&i.name),
        other,
    }
}

/// The slot the system runs from; `None` on a system without slots.
pub fn running_slot() -> Option<char> {
    info().slot
}

/// The installation of the kernel task.
pub enum Progress {
    Idle,
    /// Verifying or writing: how far, in percent.
    Busy(u8),
    Done,
    /// Why it failed, in a sentence.
    Failed(String),
}

pub fn progress() -> Progress {
    let mut p: RawProgress = unsafe { core::mem::zeroed() };
    unsafe { update_get_progress(&mut p) };
    match p.state {
        VERIFYING..=CHECKING => Progress::Busy(p.percent),
        DONE => Progress::Done,
        FAILED => Progress::Failed(text(&p.text)),
        _ => Progress::Idle,
    }
}

/// The update images of `FOLDER`, by name.
pub fn files() -> Vec<String> {
    fs::read_dir(FOLDER)
        .map(|v| v.into_iter().filter(|e| !e.is_dir && e.name.ends_with(".upd")).map(|e| e.name).collect())
        .unwrap_or_default()
}

/// What an administrator approves: "sha256:" and the hash of the image's header block. None if the file
/// cannot be read or is shorter than a header; the kernel refuses such a file and says why.
fn approval_target(path: &str) -> Option<String> {
    let mut file = fs::File::open(path, fs::Mode::Read).ok()?;
    let mut header = alloc::vec![0u8; HEADER_LEN];
    let mut n = 0;
    while n < HEADER_LEN {
        match file.read(&mut header[n..]) {
            Ok(0) | Err(_) => return None,
            Ok(got) => n += got,
        }
    }
    Some(format!("sha256:{}", crate::hex(&digest(&header))))
}

/// Why an installation was not started.
pub enum NotStarted {
    /// The administrator's dialog was closed: nothing to tell.
    Cancelled,
    Why(&'static str),
}

/// Ask an administrator to approve the image at `path` and start to install it in the background.
pub fn start(path: &str) -> Result<(), NotStarted> {
    if let Some(target) = approval_target(path) {
        match admin::ask("update-install", &target) {
            Ok(()) => {}
            Err(admin::Answer::Cancelled) => return Err(NotStarted::Cancelled),
            Err(_) => return Err(NotStarted::Why("An administrator cannot be asked right now.")),
        }
    }
    match unsafe { update_apply_start(z(path).as_ptr() as *const c_char) } {
        0 => Ok(()),
        VE_ACCES => Err(NotStarted::Why("The approval is no longer valid. Try again.")),
        VE_EXIST => Err(NotStarted::Why("Another installation is running.")),
        _ => Err(NotStarted::Why("The installation could not be started.")),
    }
}

/// Restart into the installed system: the open apps are closed first, or the person is asked.
pub fn restart() -> Result<(), &'static str> {
    match unsafe { update_restart() } {
        0 => Ok(()),
        EPERM | VE_ACCES => Err("You are not allowed to restart the system."),
        _ => Err("The system cannot restart while an update is being installed."),
    }
}
