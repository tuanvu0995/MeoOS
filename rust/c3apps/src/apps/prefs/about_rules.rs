//! What the About page says: the facts of the machine as panels of rows, and the text "Copy details" puts on
//! the clipboard. Pure logic, tested on the host (tools/test_about.rs).
//!
//! A fact that could not be read is `None` (or an empty list): it has no row, and a panel without rows is not
//! shown.
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::size;

/// Width of the "Name:" column of the copied text.
const NAME_COLUMNS: usize = 18;

pub struct Disk {
    /// Model of the disk, or what kind of disk it is. Never a serial number.
    pub name: String,
    /// Bytes.
    pub size: u64,
    /// The disk the system runs from.
    pub system: bool,
    /// A volume of this disk is mounted.
    pub mounted: bool,
}

#[derive(Default)]
pub struct Facts {
    pub version: Option<String>,
    pub arch: Option<String>,
    /// Date the system was compiled.
    pub build: Option<String>,
    /// 'A' or 'B', on a disk with two systems.
    pub slot: Option<char>,
    pub uptime_s: Option<u64>,
    pub processor: Option<String>,
    /// Logical processors; the system does not tell cores from threads.
    pub threads: usize,
    pub mhz: Option<u32>,
    /// Bytes in use and in total.
    pub memory: Option<(u64, u64)>,
    pub screen: Option<(i32, i32)>,
    pub disks: Vec<Disk>,
    /// Bytes used and in total of the file system "/".
    pub root: Option<(u64, u64)>,
    pub wired_mbps: Option<u32>,
    pub address: Option<String>,
}

pub struct Row {
    pub label: String,
    pub value: String,
    /// Draw a bar under the row, this many percent full.
    pub bar: Option<i32>,
    /// Part of the copied text.
    pub copied: bool,
}

pub struct Panel {
    pub title: &'static str,
    pub rows: Vec<Row>,
}

fn row(label: &str, value: String) -> Row {
    Row { label: String::from(label), value, bar: None, copied: true }
}

fn add(rows: &mut Vec<Row>, label: &str, value: Option<String>) {
    if let Some(v) = value {
        rows.push(row(label, v));
    }
}

/// "0.4.0, amd64"
pub fn version(f: &Facts) -> Option<String> {
    let v = f.version.as_deref()?;
    Some(match &f.arch {
        Some(a) => format!("{}, {}", v, a),
        None => String::from(v),
    })
}

/// The version number and the compile date ("27 Dec 2026") in the text of /proc/version,
/// "MeoOS version 0.4.0 (gcc ...) #1 Dec 27 2026 10:00:00".
pub fn parse_version(text: &str) -> (Option<String>, Option<String>) {
    let version = text.split_whitespace().nth(2).map(String::from);
    let date = text.rsplit_once("#1 ").and_then(|(_, stamp)| {
        let mut words = stamp.split_whitespace();
        let (month, day, year) = (words.next()?, words.next()?, words.next()?);
        Some(format!("{} {} {}", day, month, year))
    });
    (version, date)
}

/// "14 min", "2 h 14 min"
pub fn running_for(seconds: u64) -> String {
    let minutes = seconds / 60;
    match minutes / 60 {
        0 => format!("{} min", minutes),
        h => format!("{} h {} min", h, minutes % 60),
    }
}

/// "12 threads", "12 threads, 4.2 GHz"
pub fn threads(count: usize, mhz: Option<u32>) -> Option<String> {
    let mut text = match count {
        0 => return None,
        1 => String::from("1 thread"),
        n => format!("{} threads", n),
    };
    if let Some(mhz) = mhz.filter(|&m| m > 0) {
        let tenths = (mhz + 50) / 100;
        text = format!("{}, {}.{} GHz", text, tenths / 10, tenths % 10);
    }
    Some(text)
}

/// Rounded up, so that a disk with anything on it shows some of its bar.
fn percent(used: u64, total: u64) -> i32 {
    (used.min(total) as u128 * 100).div_ceil(total as u128) as i32
}

/// The name each disk goes by: a second disk of the same name is numbered.
fn disk_names(disks: &[Disk]) -> Vec<String> {
    let name = |(i, d): (usize, &Disk)| match disks[..i].iter().filter(|o| o.name == d.name).count() {
        0 => d.name.clone(),
        before => format!("{} {}", d.name, before + 1),
    };
    disks.iter().enumerate().map(name).collect()
}

fn disk_rows(f: &Facts) -> Vec<Row> {
    let mut rows = Vec::new();
    for (d, name) in f.disks.iter().zip(disk_names(&f.disks)) {
        // a reader with no medium
        if d.size == 0 {
            continue;
        }
        let root = f.root.filter(|&(_, total)| d.system && total > 0);
        let value = match root {
            Some((used, total)) => format!("{} of {}", size::short(used), size::short(total)),
            None if d.system || d.mounted => size::short(d.size),
            None => format!("{}, not in use", size::short(d.size)),
        };
        rows.push(Row { bar: root.map(|(used, total)| percent(used, total)), ..row(&name, value) });
    }
    rows
}

/// The panels of the page, top to bottom, without the empty ones.
pub fn panels(f: &Facts) -> Vec<Panel> {
    let mut system = Vec::new();
    // the first line of the copied text says the version already
    system.extend(version(f).map(|v| Row { copied: false, ..row("Version", v) }));
    add(&mut system, "Build", f.build.clone());
    let system_disk = f.disks.iter().zip(disk_names(&f.disks)).find(|(d, _)| d.system);
    let started = system_disk.map(|(_, name)| match f.slot {
        Some(slot) => format!("{}, slot {}", name, slot),
        None => name,
    });
    add(&mut system, "Started from", started);
    add(&mut system, "Running for", f.uptime_s.map(running_for));

    let mut computer = Vec::new();
    add(&mut computer, "Processor", f.processor.clone());
    add(&mut computer, "Cores", threads(f.threads, f.mhz));
    let memory = f.memory.filter(|m| m.1 > 0);
    add(&mut computer, "Memory", memory.map(|(used, total)| format!("{} of {} in use", size::short(used), size::short(total))));

    let mut graphics = Vec::new();
    add(&mut graphics, "Display", f.screen.map(|(w, h)| format!("{} x {}", w, h)));

    let mut network = Vec::new();
    add(&mut network, "Wired", f.wired_mbps.map(|m| format!("{} Mb/s", m)));
    if let Some(a) = &f.address {
        // left out of the copied text, which may be pasted in public
        network.push(Row { copied: false, ..row("Address", a.clone()) });
    }

    [("System", system), ("Computer", computer), ("Graphics", graphics), ("Disks", disk_rows(f)), ("Network", network)]
        .into_iter()
        .filter(|(_, rows)| !rows.is_empty())
        .map(|(title, rows)| Panel { title, rows })
        .collect()
}

/// The text of "Copy details": a first line with the version, then "Name:" and the value of every row.
pub fn copy_text(f: &Facts) -> String {
    let mut text = match version(f) {
        Some(v) => format!("MeoOS: {}\n", v),
        None => String::from("MeoOS\n"),
    };
    for r in panels(f).iter().flat_map(|p| &p.rows).filter(|r| r.copied) {
        let name = format!("{}:", r.label);
        // a disk's name can fill the column: the value still stands apart
        let gap = if name.len() >= NAME_COLUMNS { " " } else { "" };
        text.push_str(&format!("{:<w$}{}{}\n", name, gap, r.value, w = NAME_COLUMNS));
    }
    text
}
