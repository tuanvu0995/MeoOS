//! Reading a list is done by a process of its own that can do nothing but that: `software --read`, started with
//! no permissions, no files, no network, no windows and no programs of its own. It gets the list and what to
//! check it against on its input and answers in lines; lib/repo_list.c runs there and nowhere else. So a list
//! that found a flaw in the parser would own a process that holds two pipes, even when the program that asks runs as root.
//!
//! Input: five lines (the pinned key, the next key, the lowest serial, the time, the signature; "-" for none),
//! then the list. With a signature it is checked (repo_list_check), without one only parsed.
//! Output: "error <message>", or lines "<word> <value>" (`Listing` in repo.rs reads them).
//!
//! `software --read-drivers` does the same for a driver list (lib/driver_list.c); drivers.rs reads its answer.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int, CStr};
use crate::hex;
use meokit::process::{Command, Stdio};

/// `struct repo_list` of include/repo_list.h.
#[repr(C)]
struct List {
    name: [u8; 32],
    owner: [u8; 64],
    serial: u32,
    expires: u32,
    key: [u8; 32],
    next_key: [u8; 32],
    has_next: u8,
    nsigners: u8,
    signer: [[u8; 32]; 4],
    npackages: u32,
}

#[repr(C)]
struct Need {
    id: [u8; 32],
    abi: u16,
}

/// `struct repo_package`.
#[repr(C)]
struct RawPackage {
    id: [u8; 32],
    version: [u8; 16],
    vcode: u32,
    abi: u16,
    arch: u16,
    size: u32,
    installed: u32,
    sha256: [u8; 32],
    file: [u8; 64],
    nneeds: u8,
    needs: [Need; 4],
    title: [u8; 32],
}

// the C library writes into these: the sizes include/repo_list.h asserts
const _: () = assert!(core::mem::size_of::<List>() == 304 && core::mem::size_of::<RawPackage>() == 332);

/// `struct driver_list` of include/driver_list.h.
#[repr(C)]
struct DriverList {
    serial: u32,
    expires: u32,
    ndrivers: u32,
}

/// `struct driver_list_device`.
#[repr(C)]
struct RawDevice {
    bus: u8,
    fields: u8,
    vendor: u16,
    device: u16,
    class: u8,
    subclass: u8,
    protocol: u8,
    zero: u8,
}

/// `struct driver_list_entry`.
#[repr(C)]
struct RawDriver {
    name: [u8; 32],
    version: [u8; 16],
    vcode: u32,
    arch: u32,
    size: u32,
    interface: [u8; 32],
    sha256: [u8; 32],
    file: [u8; 64],
    title: [u8; 48],
    ndevices: u32,
    device: [RawDevice; 64],
}

const _: () = assert!(core::mem::size_of::<RawDevice>() == 10 && core::mem::size_of::<RawDriver>() == 880);

/// This processor, as the lists number it (`enum pkg_arch`).
const ARCH: u16 = if cfg!(target_arch = "x86_64") { 2 } else { 1 };

extern "C" {
    fn driver_list_check(text: *const u8, n: usize, sig: *const u8, key: *const u8, next: *const u8, min_serial: u32,
                         now: u32, out: *mut DriverList) -> c_int;
    fn driver_list_entry(text: *const u8, n: usize, i: u32, out: *mut RawDriver) -> c_int;
    fn repo_list_parse(text: *const u8, n: usize, out: *mut List) -> c_int;
    fn repo_list_package(text: *const u8, n: usize, i: u32, out: *mut RawPackage) -> c_int;
    fn repo_list_check(text: *const u8, n: usize, sig: *const u8, pinned: *const u8, next: *const u8, min_serial: u32,
                       now: u32, out: *mut List) -> c_int;
    fn repo_key_fingerprint(key: *const u8, out: *mut u8);
    fn pkg_looks_like_system(id: *const u8, name: *const u8) -> bool;     // the installer's own rule
    fn repo_strerror(err: c_int) -> *const c_char;
    fn vfs_read(fd: c_int, buf: *mut u8, n: u32) -> c_int;
}

pub fn unhex<const N: usize>(s: &str) -> Option<[u8; N]> {
    let b = s.as_bytes();
    if b.len() != 2 * N {
        return None;
    }
    let mut out = [0u8; N];
    for (i, o) in out.iter_mut().enumerate() {
        *o = u8::from_str_radix(s.get(2 * i..2 * i + 2)?, 16).ok()?;
    }
    Some(out)
}

fn text(b: &[u8]) -> &str {
    let n = b.iter().position(|&c| c == 0).unwrap_or(b.len());
    core::str::from_utf8(&b[..n]).unwrap_or("")
}

/// The reading process: standard input to standard output.
pub fn main(drivers: bool) -> c_int {
    let mut input = Vec::new();
    let mut piece = alloc::vec![0u8; 16 * 1024];
    loop {
        let n = unsafe { vfs_read(0, piece.as_mut_ptr(), piece.len() as u32) };
        if n <= 0 || input.len() > 300 * 1024 {
            break;
        }
        input.extend_from_slice(&piece[..n as usize]);
    }
    let answer = if drivers { read_drivers(&input) } else { read(&input) }.unwrap_or_else(|e| format!("error {e}\n"));
    crate::write_all(1, answer.as_bytes());
    0
}

/// The five lines before a list, and the list.
struct Request<'a> {
    pinned: Option<[u8; 32]>,
    next: Option<[u8; 32]>,
    min_serial: u32,
    now: u32,
    sig: Option<[u8; 64]>,
    data: &'a [u8],
}

fn request(input: &[u8]) -> Result<Request<'_>, String> {
    let mut rest = input;
    let mut line = || -> Result<&str, String> {
        let at = rest.iter().position(|&c| c == b'\n').ok_or_else(|| String::from("bad request"))?;
        let l = core::str::from_utf8(&rest[..at]).map_err(|_| String::from("bad request"))?;
        rest = &rest[at + 1..];
        Ok(l)
    };
    let pinned = unhex::<32>(line()?);
    let next = unhex::<32>(line()?);
    let min_serial: u32 = line()?.parse().unwrap_or(0);
    let now: u32 = line()?.parse().unwrap_or(0);
    let sig = unhex::<64>(line()?);
    Ok(Request { pinned, next, min_serial, now, sig, data: rest })
}

fn refused(r: c_int) -> String {
    let why = unsafe { CStr::from_ptr(repo_strerror(r)) };
    String::from(why.to_str().unwrap_or(""))
}

/// A driver list, always checked: only the drivers for this processor are answered.
fn read_drivers(input: &[u8]) -> Result<String, String> {
    let q = request(input)?;
    let (Some(key), Some(sig)) = (&q.pinned, &q.sig) else { return Err(String::from("bad request")) };
    let mut list = DriverList { serial: 0, expires: 0, ndrivers: 0 };
    let r = unsafe {
        driver_list_check(q.data.as_ptr(), q.data.len(), sig.as_ptr(), key.as_ptr(),
                          q.next.as_ref().map_or(core::ptr::null(), |k| k.as_ptr()), q.min_serial, q.now, &mut list)
    };
    if r != 0 {
        return Err(refused(r));
    }
    let mut out = format!("serial {}\nexpires {}\n", list.serial, list.expires);
    for i in 0..list.ndrivers {
        let mut d: RawDriver = unsafe { core::mem::zeroed() };
        let r = unsafe { driver_list_entry(q.data.as_ptr(), q.data.len(), i, &mut d) };
        if r != 0 {
            return Err(refused(r));
        }
        if d.arch != u32::from(ARCH) {
            continue;
        }
        out += &format!("driver {} {} {} {} {} {} {}\ntitle {}\n", text(&d.name), text(&d.version), d.vcode, d.size,
                        hex(&d.interface), hex(&d.sha256), text(&d.file), text(&d.title));
        for v in &d.device[..(d.ndevices as usize).min(64)] {
            out += &format!("device {} {} {} {} {} {} {}\n", v.bus, v.fields, v.vendor, v.device, v.class, v.subclass,
                            v.protocol);
        }
    }
    Ok(out)
}

fn read(input: &[u8]) -> Result<String, String> {
    let Request { pinned, next, min_serial, now, sig, data } = request(input)?;
    let mut list: List = unsafe { core::mem::zeroed() };
    let r = match &sig {
        Some(sig) => unsafe {
            repo_list_check(data.as_ptr(), data.len(), sig.as_ptr(),
                            pinned.as_ref().map_or(core::ptr::null(), |k| k.as_ptr()),
                            next.as_ref().map_or(core::ptr::null(), |k| k.as_ptr()), min_serial, now, &mut list)
        },
        None => unsafe { repo_list_parse(data.as_ptr(), data.len(), &mut list) },
    };
    if r != 0 {
        return Err(refused(r));
    }
    let mut fingerprint = [0u8; 33];
    unsafe { repo_key_fingerprint(list.key.as_ptr(), fingerprint.as_mut_ptr()) };
    let mut out = format!("name {}\nowner {}\nserial {}\nexpires {}\nfingerprint {}\nkey {}\n", text(&list.name),
                          text(&list.owner), list.serial, list.expires, text(&fingerprint), hex(&list.key));
    if list.has_next != 0 {
        out += &format!("next {}\n", hex(&list.next_key));
    }
    for s in &list.signer[..usize::from(list.nsigners).min(4)] {
        out += &format!("signer {}\n", hex(s));
    }
    for i in 0..list.npackages {
        let mut p: RawPackage = unsafe { core::mem::zeroed() };
        if unsafe { repo_list_package(data.as_ptr(), data.len(), i, &mut p) } != 0 {
            break;
        }
        if p.arch != ARCH {
            continue;
        }
        out += &format!("package {} {} {} {} {} {} {} {}\n", text(&p.id), text(&p.version), p.vcode, p.abi, p.size,
                        p.installed, hex(&p.sha256), text(&p.file));
        if p.title[0] != 0 {
            // shown before anything is installed: no name of the system (both fields are NUL terminated)
            if unsafe { pkg_looks_like_system(p.id.as_ptr(), p.title.as_ptr()) } {
                return Err(String::from("an app of the list has a name of the system"));
            }
            out += &format!("title {}\n", text(&p.title));
        }
        for n in &p.needs[..usize::from(p.nneeds).min(4)] {
            out += &format!("needs {} {}\n", text(&n.id), n.abi);
        }
    }
    Ok(out)
}

/// What a list is checked against.
#[derive(Default)]
pub struct Against {
    pub pinned: Option<[u8; 32]>,
    pub next: Option<[u8; 32]>,
    pub min_serial: u32,
    pub now: u32,
}

/// Have the reading process look at `list`. With `sig` it is checked too. Returns its lines.
pub fn ask(list: &[u8], sig: Option<&[u8]>, against: &Against) -> Result<String, String> {
    ask_as("--read", list, sig, against)
}

/// The same for a driver list, which is always checked.
pub fn ask_drivers(list: &[u8], sig: &[u8], against: &Against) -> Result<String, String> {
    ask_as("--read-drivers", list, Some(sig), against)
}

fn ask_as(mode: &str, list: &[u8], sig: Option<&[u8]>, against: &Against) -> Result<String, String> {
    let failed = |_| String::from("the list could not be read");
    let key = |k: &Option<[u8; 32]>| k.as_ref().map_or_else(|| String::from("-"), |k| hex(k));
    let head = format!("{}\n{}\n{}\n{}\n{}\n", key(&against.pinned), key(&against.next), against.min_serial,
                       against.now, sig.map_or_else(|| String::from("-"), hex));
    let mut child = Command::new("software")
        .arg(mode)
        .no_permissions()
        .no_files()
        .no_network()
        .no_windows()
        .no_spawn()
        .stdin(Stdio::Piped)
        .stdout(Stdio::Piped)
        .spawn()
        .map_err(failed)?;
    // all of the input first: the reader writes nothing before it has seen the end
    if let Some(mut input) = child.stdin.take() {
        let _ = input.write_all(head.as_bytes()).and_then(|_| input.write_all(list));
    }
    let mut out = Vec::new();
    let mut piece = alloc::vec![0u8; 16 * 1024];
    if let Some(from) = child.stdout.as_mut() {
        while let Ok(n @ 1..) = from.read(&mut piece) {
            if out.len() > 512 * 1024 {
                break;
            }
            out.extend_from_slice(&piece[..n]);
        }
    }
    let status = child.wait().map_err(failed)?;
    let out = String::from_utf8(out).map_err(|_| String::from("the list could not be read"))?;
    if let Some(why) = out.strip_prefix("error ") {
        return Err(String::from(why.trim_end()));
    }
    if !status.success() || out.is_empty() {
        return Err(String::from("the list could not be read"));
    }
    Ok(out)
}
