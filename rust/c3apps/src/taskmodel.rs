//! What Task Manager knows about tasks, apart from drawing: parsing `/proc/tasks` and `/proc/procs`, which
//! tasks are protected and which are listed, and how figures are written. Pure code, so that it is tested on
//! the host (tools/test_taskmodel.rs).
//!
//! Nothing here decides by a task's name: a program can be called anything. Whether a task is essential and
//! what kind of task it is come from the kernel; what the kernel does not say is unknown, never guessed.

use core::fmt::{self, Write};

/// Longest task name kept (the kernel's names are shorter).
pub const NAME_MAX: usize = 32;

/// Samples a task stays listed after it last used the CPU.
pub const LINGER: u8 = 5;

/// One task: its line of `/proc/tasks`, what `/proc/procs` adds to it, and the figures computed from samples.
#[derive(Clone, Copy)]
pub struct Task {
    pub pid: i32,
    /// 0 is the kernel's idle task (include/kernel.h).
    pub prio: u8,
    pub state: u8,
    pub runtime_ms: u32,
    name: [u8; NAME_MAX],
    name_len: u8,
    /// The kernel's `ESSENTIAL` column, from either file. `None`: the kernel does not say.
    pub essential: Option<bool>,
    /// `WINDOWS` of `/proc/procs`: windows the process has open.
    pub windows: Option<u32>,
    /// The task has a line in `/proc/procs`: it is a process, not a task of the kernel.
    pub process: bool,
    /// A non-empty `LABEL` of `/proc/procs`: the process is a service.
    pub service: bool,
    /// `SERIAL` of `/proc/procs`: tells two tasks apart that had the same PID one after the other.
    pub serial: Option<u32>,
    /// The memory of a process, from `/proc/procs`: what is its own (`PRIVATE_COLUMN`), or on a kernel without
    /// that column everything mapped into it (`RSS_KB`). `None` for a kernel task: not reported.
    pub memory_kb: Option<u32>,
    /// Tenths of a percent of the CPU time over the last sample.
    pub cpu_x10: u32,
    /// Samples since it was last active (stops counting at `LINGER`).
    pub quiet: u8,
}

impl Task {
    pub const EMPTY: Task = Task {
        pid: 0,
        prio: 0,
        state: 0,
        runtime_ms: 0,
        name: [0; NAME_MAX],
        name_len: 0,
        essential: None,
        windows: None,
        process: false,
        service: false,
        serial: None,
        memory_kb: None,
        cpu_x10: 0,
        quiet: 0,
    };

    pub fn name(&self) -> &str {
        core::str::from_utf8(&self.name[..self.name_len as usize]).unwrap_or("?")
    }

    fn set_name(&mut self, name: &str) {
        let mut n = name.len().min(NAME_MAX);
        while !name.is_char_boundary(n) {
            n -= 1;
        }
        self.name[..n].copy_from_slice(&name.as_bytes()[..n]);
        self.name_len = n as u8;
    }

    /// The idle task runs when nothing else does. Its time is free CPU time, not use, so it is not listed.
    pub fn is_idle(&self) -> bool {
        self.prio == 0
    }

    /// Asleep for a while: in each of the last `LINGER` samples it was not running and used less than 0.1 %.
    pub fn asleep(&self) -> bool {
        self.quiet >= LINGER
    }

    /// Whether End task is refused: the kernel says the task is essential, or it is this program. The kernel
    /// is the guard either way; this only decides what is offered.
    pub fn protected(&self, own_pid: i32) -> bool {
        self.is_idle() || self.pid == own_pid || self.essential == Some(true)
    }

    /// Whether the default view leaves the task out while it sleeps: it does, unless the task has a window as
    /// far as can be told. With `WINDOWS` that is exact. Without it, a task of the kernel counts as having
    /// none, and so does a process that is a service or essential; any other process may have one.
    pub fn hides_when_asleep(&self) -> bool {
        match self.windows {
            Some(n) => n == 0,
            None => !self.process || self.service || self.essential == Some(true),
        }
    }

    /// Whether the list shows the task. `held`: it is selected or a dialog asks about it.
    pub fn listed(&self, show_all: bool, held: bool) -> bool {
        !self.is_idle() && (show_all || held || !self.asleep() || !self.hides_when_asleep())
    }

    /// The same task as `other` (the PID was not given to a new one in between).
    pub fn same_task(&self, other: &Task) -> bool {
        let serial_ok = match (self.serial, other.serial) {
            (Some(a), Some(b)) => a == b,
            _ => true,
        };
        self.pid == other.pid && self.name() == other.name() && serial_ok
    }
}

/// The column of `/proc/procs` with the memory that ends with the process: unlike `RSS_KB` it leaves out the
/// program code and the font, which all processes share.
const PRIVATE_COLUMN: &str = "PRIVATE_KB";

/// The column names of a header line, to find columns by name.
struct Columns<'a> {
    header: &'a str,
}

impl Columns<'_> {
    fn index(&self, name: &str) -> Option<usize> {
        self.header.split(' ').filter(|c| !c.is_empty()).position(|c| c == name)
    }
}

/// Field `i` of a line. `None` for a column the file does not have and for "-" (no value).
fn field(line: &str, i: Option<usize>) -> Option<&str> {
    line.split(' ').filter(|f| !f.is_empty()).nth(i?).filter(|&f| f != "-")
}

fn number(line: &str, i: Option<usize>) -> Option<u32> {
    field(line, i)?.parse().ok()
}

fn flag(line: &str, i: Option<usize>) -> Option<bool> {
    number(line, i).map(|v| v != 0)
}

/// Read `/proc/tasks` into `out`, columns found by their header names. Returns how many tasks were read.
/// Lines without a PID, a priority, a state and a run time are skipped.
pub fn parse_tasks(text: &str, out: &mut [Task]) -> usize {
    let mut lines = text.lines();
    let cols = Columns { header: lines.next().unwrap_or("") };
    let (pid, prio, state) = (cols.index("PID"), cols.index("PRI"), cols.index("STATE"));
    let (runtime, name, essential) = (cols.index("RUNTIME_MS"), cols.index("NAME"), cols.index("ESSENTIAL"));
    let mut n = 0;
    for line in lines {
        if n == out.len() {
            break;
        }
        let (Some(id), Some(pri), Some(st), Some(ms)) =
            (number(line, pid), number(line, prio), number(line, state), number(line, runtime))
        else {
            continue;
        };
        let mut t = Task { pid: id as i32, prio: pri as u8, state: st as u8, runtime_ms: ms, ..Task::EMPTY };
        t.set_name(field(line, name).unwrap_or("?"));
        t.essential = flag(line, essential);
        out[n] = t;
        n += 1;
    }
    n
}

/// Add what `/proc/procs` says to the tasks it names (its `PID` is the task's number). Columns are found by
/// name; a missing column or "-" leaves the value unknown. `EXE`, the last column, may contain spaces and is
/// not read.
pub fn merge_procs(text: &str, tasks: &mut [Task]) {
    let mut lines = text.lines();
    let cols = Columns { header: lines.next().unwrap_or("") };
    let pid = cols.index("PID");
    let serial = cols.index("SERIAL");
    let memory = cols.index(PRIVATE_COLUMN).or_else(|| cols.index("RSS_KB"));
    let (windows, essential, label) = (cols.index("WINDOWS"), cols.index("ESSENTIAL"), cols.index("LABEL"));
    for line in lines {
        let Some(id) = number(line, pid) else { continue };
        let Some(t) = tasks.iter_mut().find(|t| t.pid == id as i32) else { continue };
        t.process = true;
        t.serial = number(line, serial);
        t.memory_kb = number(line, memory);
        t.windows = number(line, windows);
        t.service = field(line, label).is_some();
        // either file is enough to protect a task
        if let Some(e) = flag(line, essential) {
            t.essential = Some(e || t.essential == Some(true));
        }
    }
}

/// Memory of a process: "8.1M", "1.2G"; "-" when unknown.
pub fn write_memory(out: &mut impl Write, kb: Option<u32>) -> fmt::Result {
    let Some(kb) = kb else { return out.write_str("-") };
    let (unit, suffix) = if kb < 1000 * 1024 { (1024u64, 'M') } else { (1024 * 1024, 'G') };
    let tenths = (kb as u64 * 10 + unit / 2) / unit;
    write!(out, "{}.{}{}", tenths / 10, tenths % 10, suffix)
}

/// Used and total memory of the machine: "0.62/2.0G", or "62/128M" under 1 GiB.
pub fn write_usage(out: &mut impl Write, used_kb: u32, total_kb: u32) -> fmt::Result {
    const GIB_KB: u64 = 1024 * 1024;
    let (used, total) = (used_kb as u64, total_kb as u64);
    if total < GIB_KB {
        return write!(out, "{}/{}M", (used + 512) / 1024, (total + 512) / 1024);
    }
    let u = (used * 100 + GIB_KB / 2) / GIB_KB;
    let t = (total * 10 + GIB_KB / 2) / GIB_KB;
    write!(out, "{}.{:02}/{}.{}G", u / 100, u % 100, t / 10, t % 10)
}

/// A byte rate in the short form of the Network meter: "512", "42K", "1.5M".
pub fn write_rate(out: &mut impl Write, bytes: u64) -> fmt::Result {
    if bytes < 1024 {
        write!(out, "{}", bytes)
    } else if bytes < 1024 * 1024 {
        write!(out, "{}K", bytes / 1024)
    } else {
        let tenths = bytes * 10 / (1024 * 1024);
        write!(out, "{}.{}M", tenths / 10, tenths % 10)
    }
}

/// The least a network graph spans, so that idle chatter does not fill it (bytes per second).
pub const RATE_SCALE_FLOOR: u32 = 100 * 1024;

/// The top of a network graph: the highest of the rates it shows, at least `RATE_SCALE_FLOOR`.
pub fn rate_scale(shown: impl Iterator<Item = u32>) -> u32 {
    shown.max().unwrap_or(0).max(RATE_SCALE_FLOOR)
}

/// `value` as a percentage (0..=100) of a graph that spans `scale`.
pub fn percent_of(value: u32, scale: u32) -> u8 {
    (value as u64 * 100 / scale.max(1) as u64).min(100) as u8
}
