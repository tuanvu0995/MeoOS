//! Device firmware (docs/drivers/firmware.md): what drivers asked for (/proc/firmware), and installing a file the user
//! downloaded. The kernel reads the file again, checks the approval against its bytes and keeps it under
//! /data/firmware.

use crate::{admin, digest, hex, z};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int};
use meokit::fs;

extern "C" {
    fn c3_firmware_install(path: *const c_char, name: *const c_char, why: *mut c_char, max: c_int) -> c_int;
    fn c3_firmware_remove(name: *const c_char, why: *mut c_char, max: c_int) -> c_int;
}

/// `FIRMWARE_DIR` and `FIRMWARE_MAX_FILE` of include/firmware.h.
pub const DIR: &str = "/data/firmware";
const MAX_FILE: usize = 8 * 1024 * 1024;

#[derive(Clone, Copy, PartialEq)]
pub enum State {
    Missing,
    /// Not installed, and the device works without it.
    Optional,
    Loaded,
    /// Installed since the system started: a restart puts it to use.
    Added,
}

/// A file a driver asked for since the system started.
pub struct Want {
    pub state: State,
    pub driver: String,
    /// Below `DIR`.
    pub name: String,
    /// What the device is called.
    pub device: String,
}

pub fn wants() -> Vec<Want> {
    let text = fs::read_to_string("/proc/firmware").unwrap_or_default();
    text.lines()
        .filter_map(|line| {
            let mut w = line.splitn(4, ' ');
            let state = match w.next()? {
                "missing" => State::Missing,
                "optional" => State::Optional,
                "loaded" => State::Loaded,
                "added" => State::Added,
                _ => return None,
            };
            let (driver, name, device) = (w.next()?, w.next()?, w.next()?);
            Some(Want { state, driver: String::from(driver), name: String::from(name), device: String::from(device) })
        })
        .collect()
}

fn base(path: &str) -> &str {
    path.rsplit('/').next().unwrap_or(path)
}

fn ending(name: &str) -> &str {
    base(name).rsplit_once('.').map_or("", |(_, e)| e)
}

/// The name under which a picked file is kept: the wanted file of that name, loaded or not. From the button of a
/// device's row (`driver`), a file of another name also goes to the device's only missing file with the same ending
/// (a maker's file is often named for the chip, the driver's for the device).
pub fn name_for(driver: Option<&str>, picked: &str) -> Result<String, String> {
    let wants = wants();
    let mine = || wants.iter().filter(|w| driver.is_none_or(|d| w.driver == d));
    if let Some(w) = mine().find(|w| base(&w.name) == base(picked)) {
        return Ok(w.name.clone());
    }
    let mut missing = mine().filter(|w| w.state == State::Missing);
    if driver.is_none() {
        return Err(String::from(match missing.next() {
            Some(_) => "use Add file in the device's row",
            None => "no driver asked for a file of this name",
        }));
    }
    let first = missing.next().ok_or_else(|| String::from("no device is missing this file"))?;
    if ending(&first.name) != ending(picked) {
        return Err(format!("this device needs {}", base(&first.name)));
    }
    Ok(first.name.clone())
}

fn result(r: c_int, why: &[u8]) -> Result<(), String> {
    if r == 0 {
        return Ok(());
    }
    let n = why.iter().position(|&c| c == 0).unwrap_or(0);
    let why = String::from_utf8_lossy(&why[..n]).into_owned();
    Err(if why.is_empty() { format!("the system refused it ({r})") } else { why })
}

/// Keep the file at `path` as `DIR`/`name`. Root installs any name; others, a name a driver asked for, with an
/// administrator's approval.
pub fn install(path: &str, name: &str) -> Result<(), String> {
    let data = fs::read_limited(path, MAX_FILE).map_err(|_| String::from("cannot read the file, or it is too large"))?;
    admin::require_unless_root("firmware-install", &format!("sha256:{} {name}", hex(&digest(&data))))?;
    let mut why = [0u8; 128];
    let r = unsafe {
        c3_firmware_install(z(path).as_ptr() as *const c_char, z(name).as_ptr() as *const c_char,
                            why.as_mut_ptr() as *mut c_char, why.len() as c_int)
    };
    result(r, &why)
}

pub fn remove(name: &str) -> Result<(), String> {
    let mut why = [0u8; 128];
    let r = unsafe { c3_firmware_remove(z(name).as_ptr() as *const c_char, why.as_mut_ptr() as *mut c_char, why.len() as c_int) };
    result(r, &why)
}

/// The installed files, as names below `DIR`, in order.
pub fn installed() -> Vec<String> {
    let mut out = Vec::new();
    walk("", 0, &mut out);
    out.sort();
    out
}

fn walk(below: &str, depth: u32, out: &mut Vec<String>) {
    let Ok(entries) = fs::read_dir(&format!("{DIR}/{below}")) else { return };
    for e in entries {
        let name = if below.is_empty() { e.name.clone() } else { format!("{below}/{}", e.name) };
        if e.is_dir {
            if depth < 2 {
                walk(&name, depth + 1, out);
            }
        } else {
            out.push(name);
        }
    }
}
