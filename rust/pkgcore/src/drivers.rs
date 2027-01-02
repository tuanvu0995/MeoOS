//! Drivers for the devices of this machine that have none (docs/drivers/missing-drivers.md). The MeoOS repository offers them,
//! whose address and key are part of the build (`driver_repo_url`, include/c3os_syscall.h), and after it the
//! repositories an administrator added, each with its own list signed by its own key.
//!
//! What fits is decided here, from /proc/hardware and the downloaded list: nothing about the hardware is sent. The
//! kernel checks a driver file again by itself before it keeps it (signature, processor, interface, version).
//!
//! The GPU desktop has a row of its own: its driver is in the system, what is missing is a package (meo-vulkan).
//! /proc/gpudesktop says where it stands (docs/graphics/gpu-compositor.md, "At boot"), and only the MeoOS repository's package
//! list (repo.list, beside drivers.list) can offer it.

use crate::reader::{self, unhex, Against};
use crate::{admin, digest, firmware, hex, pkg, z};
use crate::repo::{self, Package};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int, CStr};
use meokit::{fs, settings};

/// `struct missing_device` of include/driver_notice.h.
#[repr(C)]
#[derive(Clone, Copy)]
struct RawMissing {
    id: [u8; 24],
    kind: *const c_char,
}

/// `MISSING_MAX` of include/driver_notice.h.
const MISSING_MAX: usize = 16;
/// 64 drivers with 64 devices each stay below it.
const LIST_MAX: usize = 256 * 1024;
/// The serial of the newest list seen. The list is public and expires, and the kernel refuses older drivers: this
/// only keeps a server from going back to an old list. An added repository has "drivers.<its id>".
const SERIAL: &str = "drivers.serial";
/// The same for the MeoOS repository's package list, as far as this page reads it.
const PACKAGES_SERIAL: &str = "drivers.packages";

extern "C" {
    static driver_repo_url: [c_char; 0];
    static driver_repo_key: [u8; 32];
    fn missing_devices(hardware: *const c_char, out: *mut RawMissing, max: u32) -> u32;
    fn c3_driver_install(path: *const c_char, repo: *const c_char, why: *mut c_char, max: c_int) -> c_int;
    fn c3_driver_remove(name: *const c_char, why: *mut c_char, max: c_int) -> c_int;
}

/// The devices a driver is for: `struct driver_list_device`, only the fields named in `fields` count.
#[derive(Clone)]
struct Match {
    bus: u8,
    fields: u8,
    /// vendor, device, class, subclass, protocol: in the order of the bits of `fields`
    values: [u16; 5],
}

const DEVICE_ID: u8 = 2;

/// Who offers a driver. `id` and `name` are "" for the MeoOS repository.
#[derive(Clone, Default)]
pub struct Source {
    pub id: String,
    pub name: String,
    url: String,
}

#[derive(Clone)]
pub struct Driver {
    pub name: String,
    pub version: String,
    pub title: String,
    pub source: Source,
    vcode: u32,
    interface: [u8; 32],
    file: Package,
    devices: Vec<Match>,
}

impl Driver {
    pub fn size(&self) -> u32 {
        self.file.size
    }
}

/// A line of /proc/hardware.
struct Device {
    bus: u8,
    values: [u16; 5],
}

/// A module of the data partition, from /proc/modules.
struct Module {
    name: String,
    vcode: u32,
    state: String,
    reason: String,
}

/// What the Drivers page has a row for.
pub enum Row {
    Available { id: String, kind: String, driver: Driver },
    Unsupported { id: String, kind: String },
    /// The list could not be had: why.
    Unknown { id: String, kind: String, why: String },
    /// Installed or removed since the system started.
    Restart { name: String, title: String, removed: bool },
    Failed { name: String, title: String, why: String },
    /// The graphics driver is there and the package of the GPU desktop can be installed.
    Graphics { id: String, kind: String, package: Package },
    /// That package is installed and being tried.
    Starting { id: String, kind: String },
    /// A driver waits for a firmware file the user has to get (docs/drivers/firmware.md).
    Firmware { id: String, kind: String, driver: String, file: String },
    /// A file for this device was installed since the system started: firmware, or a driver from a file.
    Added { id: String, kind: String },
}

/// Is `name` of a Restart or Failed row a package (the GPU desktop's) and not a driver? A driver's name can't hold a
/// hyphen.
pub fn is_package(name: &str) -> bool {
    name.contains('-')
}

fn device(line: &str) -> Option<(String, Device)> {
    let mut w = line.split(' ');
    let (bus, _place, ids, class) = (w.next()?, w.next()?, w.next()?, w.next()?);
    let (vendor, product) = ids.split_once(':')?;
    let hex16 = |s: &str| u16::from_str_radix(s, 16).ok();
    let mut c = class.split('.').map(hex16);
    let number = match bus {
        "pci" => 1,
        "usb" => 2,
        "virtio" => 3,
        _ => return None,
    };
    let values = [hex16(vendor)?, hex16(product)?, c.next()??, c.next()??, c.next()??];
    Some((format!("{bus} {ids}"), Device { bus: number, values }))
}

/// How well a driver fits a device, by the rule of kernel/driver_match.c: an id before a class. 0: not at all.
fn fit(driver: &Driver, have: &Device) -> u8 {
    fits(&driver.devices, have)
}

fn fits(devices: &[Match], have: &Device) -> u8 {
    devices.iter()
        .filter(|m| m.bus == have.bus && (0..5).all(|i| m.fields & 1 << i == 0 || m.values[i] == have.values[i]))
        .map(|m| if m.fields & DEVICE_ID != 0 { 2 } else { 1 })
        .max()
        .unwrap_or(0)
}

/// The interface of the running kernel and the installed modules.
fn modules() -> Result<([u8; 32], Vec<Module>), String> {
    let text = fs::read_to_string("/proc/modules").map_err(|_| String::from("this system has no driver modules"))?;
    let mut lines = text.lines();
    let interface = lines.next().and_then(|l| l.strip_prefix("interface ")).and_then(unhex::<32>)
        .ok_or_else(|| String::from("this system has no driver modules"))?;
    let modules = lines.filter_map(|l| {
        let mut w = l.splitn(4, ' ');
        Some(Module {
            name: String::from(w.next()?),
            vcode: w.next()?.parse().ok()?,
            state: String::from(w.next()?),
            reason: String::from(w.next().unwrap_or("")),
        })
    }).collect();
    Ok((interface, modules))
}

fn address() -> Result<&'static str, String> {
    let url = unsafe { CStr::from_ptr(driver_repo_url.as_ptr()) }.to_str().unwrap_or("");
    if url.is_empty() { Err(String::from("no driver repository is set up")) } else { Ok(url) }
}

/// Check a list with its signature and note its serial under `setting`.
fn list(from: &Source, setting: &str, data: &[u8], against: impl FnOnce(u32) -> Against) -> Result<Vec<Driver>, String> {
    let sig = repo::fetch(&from.url, "drivers.list.sig", 64)?;
    if sig.len() != 64 {
        return Err(String::from("invalid signature"));
    }
    let seen = settings::get_string(setting).and_then(|s| s.parse().ok()).unwrap_or(0);
    let (serial, mut drivers) = read(&reader::ask_drivers(data, &sig, &against(seen))?)?;
    if serial > seen {
        let _ = settings::set_string(setting, &format!("{serial}"));
    }
    for d in &mut drivers {
        d.source = from.clone();
    }
    Ok(drivers)
}

fn main_list() -> Result<Vec<Driver>, String> {
    let from = Source { url: String::from(address()?), ..Source::default() };
    let data = repo::fetch(&from.url, "drivers.list", LIST_MAX)?;
    list(&from, SERIAL, &data, |min_serial| Against {
        pinned: Some(unsafe { driver_repo_key }),
        next: None,
        min_serial,
        now: settings::now_utc(),
    })
}

/// The drivers of an added repository. Most have only apps: no list there is no error, but no answer is one.
fn added_list(repo: &repo::Added) -> Result<Vec<Driver>, String> {
    let known = repo::stored(&repo.id)?;
    let from = Source { id: repo.id.clone(), name: String::from(known.name()), url: repo.url.clone() };
    let said = |why: String| format!("{}: {why}", from.name);
    if from.url.starts_with('/') && fs::metadata(&from.url).is_ok()
        && fs::metadata(&format!("{}/drivers.list", from.url.trim_end_matches('/'))).is_err()
    {
        return Ok(Vec::new());
    }
    let data = match repo::fetch(&from.url, "drivers.list", LIST_MAX) {
        Err(why) if why == "the server answered 404" => return Ok(Vec::new()),
        data => data.map_err(said)?,
    };
    list(&from, &format!("drivers.{}", repo.id), &data, |min_serial| known.against(min_serial)).map_err(said)
}

/// Every driver on offer, the MeoOS repository's first, and why a list could not be had. An error is never the same
/// as an empty list.
fn lists() -> (Vec<Driver>, Option<String>) {
    let (mut drivers, mut trouble) = (Vec::new(), None);
    for l in core::iter::once(main_list()).chain(repo::added().iter().map(added_list)) {
        match l {
            Ok(l) => drivers.extend(l),
            Err(why) => {
                trouble.get_or_insert(why);
            }
        }
    }
    (drivers, trouble)
}

/// The answer of the reading process.
fn read(answer: &str) -> Result<(u32, Vec<Driver>), String> {
    let bad = || String::from("the list could not be read");
    let (mut serial, mut drivers) = (0, Vec::<Driver>::new());
    for line in answer.lines() {
        let (word, value) = line.split_once(' ').ok_or_else(bad)?;
        match word {
            "serial" => serial = value.parse().map_err(|_| bad())?,
            "driver" => {
                let w: Vec<&str> = value.split(' ').collect();
                let [name, version, vcode, size, interface, sha256, file] = w[..] else { return Err(bad()) };
                drivers.push(Driver {
                    name: String::from(name),
                    version: String::from(version),
                    title: String::new(),
                    source: Source::default(),
                    vcode: vcode.parse().map_err(|_| bad())?,
                    interface: unhex(interface).ok_or_else(bad)?,
                    file: Package {
                        id: String::from(name),
                        size: size.parse().map_err(|_| bad())?,
                        sha256: unhex(sha256).ok_or_else(bad)?,
                        file: String::from(file),
                        ..Package::default()
                    },
                    devices: Vec::new(),
                });
            }
            "title" => drivers.last_mut().ok_or_else(bad)?.title = String::from(value),
            "device" => {
                let n: Vec<u16> = value.split(' ').filter_map(|v| v.parse().ok()).collect();
                let [bus, fields, values @ ..] = &n[..] else { return Err(bad()) };
                drivers.last_mut().ok_or_else(bad)?.devices.push(Match {
                    bus: *bus as u8,
                    fields: *fields as u8,
                    values: values.try_into().map_err(|_| bad())?,
                });
            }
            _ => {}
        }
    }
    Ok((serial, drivers))
}

/// The rows of the drivers that asked for a firmware file: one each, for the first file missing.
fn firmware_rows(hardware: &str) -> Vec<Row> {
    let wants = firmware::wants();
    let mut out = Vec::new();
    for (i, w) in wants.iter().enumerate() {
        if wants[..i].iter().any(|o| o.driver == w.driver) {
            continue;
        }
        let mine = || wants.iter().filter(|o| o.driver == w.driver);
        let id = hardware.lines()
            .find_map(|line| {
                let h: Vec<&str> = line.split(' ').collect();
                let [bus, _place, ids, _class, driver, _] = h[..] else { return None };
                (driver == w.driver).then(|| format!("{bus} {ids}"))
            })
            .unwrap_or_default();
        let kind = w.device.clone();
        if let Some(m) = mine().find(|o| o.state == firmware::State::Missing) {
            out.push(Row::Firmware { id, kind, driver: w.driver.clone(), file: String::from(m.name.rsplit('/').next().unwrap_or("")) });
        } else if mine().any(|o| o.state == firmware::State::Added) {
            out.push(Row::Added { id, kind });
        }
    }
    out
}

/// The devices without a driver that the notice counts too (kernel/driver_missing.c): id and kind.
fn missing(hardware: &str) -> Vec<(String, String)> {
    let mut raw = [RawMissing { id: [0; 24], kind: core::ptr::null() }; MISSING_MAX];
    let n = unsafe { missing_devices(z(hardware).as_ptr() as *const c_char, raw.as_mut_ptr(), MISSING_MAX as u32) };
    raw[..(n as usize).min(MISSING_MAX)].iter().map(|m| {
        let end = m.id.iter().position(|&c| c == 0).unwrap_or(m.id.len());
        let kind = unsafe { CStr::from_ptr(m.kind) };
        (String::from_utf8_lossy(&m.id[..end]).into_owned(), kind.to_string_lossy().into_owned())
    }).collect()
}

/// Is `d` worth installing where the module `m` of its name is already? Not the one that just failed here.
fn replaces(d: &Driver, m: &Module) -> bool {
    m.state == "removed" || d.vcode > m.vcode || (m.state == "unused" && m.reason.contains("interface"))
}

/// A driver installed from a file in this run of the window: what it is for is known from the file only.
#[derive(Clone)]
pub struct LocalDriver {
    name: String,
    devices: Vec<Match>,
}

/// `struct kmod_header` and `struct driver_device` of include/kmod.h and include/driver.h: the sizes, and where the
/// fields are that are read here. The kernel checks the file; this only words the question and the row.
const KMOD_HEADER: usize = 128;
const KMOD_MAX_FILE: usize = 1024 * 1024;
const DEVICE_LEN: usize = 10;

fn module_file(data: &[u8]) -> Option<(LocalDriver, u32)> {
    if data.len() < KMOD_HEADER || !data.starts_with(b"MEOKMOD1") {
        return None;
    }
    let word = |at: usize| data.get(at..at + 4).map(|b| u32::from_le_bytes([b[0], b[1], b[2], b[3]]));
    let (text, version) = (word(24)? as usize, word(52)?);
    let name = data[88..120].split(|&c| c == 0).next()?;
    if name.is_empty() || !name.iter().all(|&c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == b'_') {
        return None;
    }
    // the device list lies in rodata, which follows the text in the file and starts at a page in the image
    let (list, count) = (word(120)? as usize, word(124)? as usize);
    let at = (KMOD_HEADER + text).checked_add(list.checked_sub(text.next_multiple_of(4096))?)?;
    let devices = data.get(at..at.checked_add(count.min(64) * DEVICE_LEN)?)?
        .chunks_exact(DEVICE_LEN)
        .map(|d| {
            let half = |i: usize| u16::from_le_bytes([d[i], d[i + 1]]);
            Match { bus: d[0], fields: d[1], values: [half(2), half(4), d[6].into(), d[7].into(), d[8].into()] }
        })
        .collect();
    Some((LocalDriver { name: String::from_utf8_lossy(name).into_owned(), devices }, version))
}

/// Install the driver file at `path`, from a stick or a folder, with no network. The kernel takes only one signed
/// with the system's key, as for `module install`.
pub fn install_file(path: &str) -> Result<LocalDriver, String> {
    let data = fs::read_limited(path, KMOD_MAX_FILE).map_err(|_| String::from("cannot read the file, or it is too large"))?;
    let (driver, version) = module_file(&data).ok_or_else(|| String::from("not a driver module"))?;
    admin::require_unless_root("driver-install", &format!("sha256:{} {version} {}", hex(&digest(&data)), driver.name))?;
    let mut why = [0u8; 128];
    let r = unsafe {
        c3_driver_install(z(path).as_ptr() as *const c_char, z("").as_ptr() as *const c_char, why.as_mut_ptr() as *mut c_char, why.len() as c_int)
    };
    result(r, &why)?;
    Ok(driver)
}

pub fn rows() -> Result<Vec<Row>, String> {
    rows_with(&[])
}

/// `rows`, knowing what was installed from files: such a device says "Restart to finish" in its own row.
pub fn rows_with(local: &[LocalDriver]) -> Result<Vec<Row>, String> {
    let hardware = fs::read_to_string("/proc/hardware").map_err(|_| String::from("cannot read the list of devices"));
    let firmware = firmware_rows(hardware.as_deref().unwrap_or(""));
    // a system without driver modules still has drivers that need firmware
    let (interface, modules) = match modules() {
        Err(_) if !firmware.is_empty() => return Ok(firmware),
        m => m?,
    };
    let hardware = hardware?;
    let devices: Vec<(String, Device)> = hardware.lines().filter_map(device).collect();
    let missing = missing(&hardware);
    let graphics = graphics(&hardware);
    let mut shown: Vec<&Module> = modules.iter()
        .filter(|m| ["installed", "removed", "failed", "unused"].contains(&m.state.as_str()))
        .collect();
    let mut out: Vec<Row> = graphics.into_iter().collect();
    // a driver that waits for its file gets that row, not "Did not start"
    shown.retain(|m| !firmware.iter().any(|r| matches!(r, Row::Firmware { driver, .. } if *driver == m.name)));
    out.extend(firmware);
    if missing.is_empty() && shown.is_empty() {
        return Ok(out); // nothing to ask a server about
    }
    let (listed, trouble) = lists();
    let title = |name: &str| {
        listed.iter().find(|d| d.name == name)
            .map_or_else(|| String::from(name), |d| d.title.clone())
    };
    for (id, kind) in missing {
        let from_file = local.iter().find(|l| {
            devices.iter().any(|(i, have)| *i == id && fits(&l.devices, have) > 0)
        });
        if let Some(l) = from_file {
            if let Some(at) = shown.iter().position(|m| m.name == l.name && m.state == "installed") {
                shown.remove(at);
                out.push(Row::Added { id, kind });
                continue;
            }
        }
        // one id may have several lines: a USB device has one for each of its interfaces
        // MeoOS's own driver before any other, however well that one fits
        let best = listed.iter().filter(|d| d.interface == interface)
            .map(|d| (devices.iter().filter(|(i, _)| *i == id).map(|(_, h)| fit(d, h)).max().unwrap_or(0), d))
            .filter(|(f, _)| *f > 0)
            .max_by_key(|(f, d)| (d.source.id.is_empty(), *f, d.vcode));
        let Some((_, d)) = best else {
            out.push(match &trouble {
                Some(why) => Row::Unknown { id, kind, why: why.clone() },
                None => Row::Unsupported { id, kind },
            });
            continue;
        };
        match shown.iter().position(|m| m.name == d.name) {
            Some(at) if shown[at].state == "installed" || !replaces(d, shown[at]) => continue, // its own row says it
            Some(at) => {
                shown.remove(at);
            }
            None => {}
        }
        out.push(Row::Available { id, kind, driver: d.clone() });
    }
    for m in shown {
        let (name, title) = (m.name.clone(), title(&m.name));
        out.push(match m.state.as_str() {
            "installed" | "removed" => Row::Restart { name, title, removed: m.state == "removed" },
            _ => Row::Failed { name, title, why: m.reason.clone() },
        });
    }
    Ok(out)
}

/// What /proc/gpudesktop says: the phase, and the package with the versions accepted (`min`, and below `end`).
struct Desktop {
    phase: String,
    package: String,
    min: u32,
    end: u32,
    why: String,
}

impl Desktop {
    /// Is an accepted version of the package installed? The service looks only every few seconds.
    fn installed(&self) -> bool {
        pkg::info(&self.package).is_some_and(|i| i.vcode >= self.min && i.vcode < self.end)
    }
}

fn desktop() -> Option<Desktop> {
    let text = fs::read_to_string("/proc/gpudesktop").ok()?;
    let mut d = Desktop { phase: String::new(), package: String::new(), min: 0, end: 0, why: String::new() };
    for line in text.lines() {
        match line.split_once(' ') {
            Some(("phase", phase)) => d.phase = String::from(phase),
            Some(("needs", needs)) => {
                let mut w = needs.split(' ');
                d.package = String::from(w.next()?);
                d.min = w.next()?.parse().ok()?;
                d.end = w.next()?.parse().ok()?;
            }
            Some(("why", why)) => d.why = String::from(why),
            _ => {}
        }
    }
    (!d.package.is_empty()).then_some(d)
}

/// The graphics card the row is about: its id (as for the other rows; "" if none is found) and what it is called.
fn graphics_card(hardware: &str) -> (String, String) {
    let id = hardware.lines()
        .find_map(|line| {
            let w: Vec<&str> = line.split(' ').collect();
            let [bus, _place, ids, class, driver, _] = w[..] else { return None };
            (class.starts_with("03.") && driver != "-").then(|| format!("{bus} {ids}"))
        })
        .unwrap_or_default();
    let kind = if id.starts_with("pci 8086:") { "Intel graphics" } else { "Graphics card" };
    (id, String::from(kind))
}

/// The package of the GPU desktop in the MeoOS repository, in a version this system accepts. None: the list is good and
/// has none, or the build has no repository.
fn offer(d: &Desktop) -> Result<Option<Package>, String> {
    let Ok(url) = address() else { return Ok(None) };
    let seen = settings::get_string(PACKAGES_SERIAL).and_then(|s| s.parse().ok()).unwrap_or(0);
    let list = repo::official(url, unsafe { driver_repo_key }, seen)?;
    if list.expired() {
        return Err(String::from("the repository's list has expired"));
    }
    if list.serial > seen {
        let _ = settings::set_string(PACKAGES_SERIAL, &format!("{}", list.serial));
    }
    Ok(list.packages().iter()
        .find(|p| p.id == d.package && p.vcode >= d.min && p.vcode < d.end && p.abi > 0)
        .cloned())
}

/// The row of the GPU desktop, if it has one.
fn graphics(hardware: &str) -> Option<Row> {
    let d = desktop()?;
    let (id, kind) = graphics_card(hardware);
    let name = d.package.clone();
    match d.phase.as_str() {
        "package" if d.installed() => Some(Row::Starting { id, kind }),
        "package" => match offer(&d) {
            Ok(package) => package.map(|package| Row::Graphics { id, kind, package }),
            Err(why) => Some(Row::Unknown { id, kind, why }),
        },
        "starting" => Some(Row::Starting { id, kind }),
        "blocked" => Some(Row::Failed { name, title: kind, why: d.why }),
        "lost" => Some(Row::Restart { name, title: kind, removed: false }),
        _ => None,
    }
}

/// Is the package of the GPU desktop still being tried? No server is asked: for a window that waits.
pub fn graphics_starting() -> bool {
    desktop().is_some_and(|d| d.phase == "starting" || (d.phase == "package" && d.installed()))
}

/// Download the package of the GPU desktop and install it. It is used at once, without a restart.
fn install_graphics(d: &Desktop, progress: &mut dyn FnMut(u64, u64) -> bool) -> Result<(), String> {
    if d.phase != "package" {
        return Err(String::from("not offered for this computer"));
    }
    let package = offer(d)?.ok_or_else(|| String::from("not offered for this computer"))?;
    let from = address()?;
    let path = repo::bring(from, &package, &format!("{}.c3pkg", d.package), progress)?;
    let done = repo::checked(&path, &package).and_then(|()| pkg::install(&path));
    if !from.starts_with('/') {
        let _ = fs::remove(&path);
    }
    done
}

/// The kernel's answer: 0, or its reason.
fn result(r: c_int, why: &[u8]) -> Result<(), String> {
    if r == 0 {
        return Ok(());
    }
    let n = why.iter().position(|&c| c == 0).unwrap_or(0);
    let why = String::from_utf8_lossy(&why[..n]).into_owned();
    Err(if why.is_empty() { format!("the system refused it ({r})") } else { why })
}

/// Download the driver `name` of the repository `source` ("" for MeoOS's) that fits a device of this machine and
/// install it. It is used after a restart. The name of the GPU desktop's package installs that instead.
pub fn install(name: &str, source: &str, progress: &mut dyn FnMut(u64, u64) -> bool) -> Result<(), String> {
    if let Some(d) = desktop().filter(|d| d.package == name) {
        return if source.is_empty() { install_graphics(&d, progress) } else { Err(String::from("not offered for this computer")) };
    }
    let driver = rows()?.into_iter()
        .find_map(|r| match r {
            Row::Available { driver, .. } if driver.name == name && driver.source.id == source => Some(driver),
            _ => None,
        })
        .ok_or_else(|| String::from("not offered for this computer"))?;
    let from = driver.source.url.as_str();
    let path = repo::bring(from, &driver.file, &format!("{name}.kmod"), progress)?;
    let done = repo::checked(&path, &driver.file).and_then(|()| {
        let mut target = format!("sha256:{} {} {name}", hex(&driver.file.sha256), driver.vcode);
        if !source.is_empty() {
            target = format!("{target} {from}"); // the dialog shows where it comes from
        }
        admin::require_unless_root("driver-install", &target)?;
        let mut why = [0u8; 128];
        let r = unsafe {
            c3_driver_install(z(&path).as_ptr() as *const c_char, z(source).as_ptr() as *const c_char, why.as_mut_ptr() as *mut c_char, why.len() as c_int)
        };
        result(r, &why)
    });
    if !from.starts_with('/') {
        let _ = fs::remove(&path);
    }
    done
}

pub fn remove(name: &str) -> Result<(), String> {
    if desktop().is_some_and(|d| d.package == name) {
        pkg::remove(name, 0)?;
        // The service looks every few seconds. Wait for it to have seen that the package is gone (it then removes the
        // crash mark): the next look at the rows offers it again, and an install right after is a new try.
        for _ in 0..40 {
            if desktop().is_none_or(|d| d.phase != "blocked") {
                break;
            }
            meokit::sys::sleep_ms(200);
        }
        return Ok(());
    }
    admin::require_unless_root("driver-remove", name)?;
    let mut why = [0u8; 128];
    let r = unsafe {
        c3_driver_remove(z(name).as_ptr() as *const c_char, why.as_mut_ptr() as *mut c_char, why.len() as c_int)
    };
    result(r, &why)
}
