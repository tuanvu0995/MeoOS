//! Task Manager: titled panels for CPU, memory and network, and the process table (design-system.md,
//! "Task Manager"). See docs/apps/taskmgr.md.
//!
//! It samples once a second, keeps history in fixed ring buffers and asks the toolkit for its next frame
//! only when the next sample is due. What it knows about a task, and every decision about one, is in
//! `crate::taskmodel`.
//!
//! A panel is shown only when the kernel has the data for it; the others take its space.

use crate::taskmodel::{self, Task, LINGER};
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use core::ffi::{c_char, c_int, c_void};
use meokit::fs;
use meokit::gfx::{font_height, text_width, Color, Font, Surface};
use meokit::size;
use meokit::sys;
use meokit::theme_tokens as tokens;
use meokit::ui::{self, key, theme, Rect, TableEvent, Ui, FILL};

// ---------------------------------------------------------------------------------------------- kernel

/// struct net_info (include/netinfo.h, network device layer).
#[repr(C)]
struct NetInfo {
    name: [u8; 8],
    driver: [u8; 24],
    kind: u32,
    flags: u32,
    mtu: u32,
    mac: [u8; 6],
    pad: [u8; 2],
    ip: u32,
    netmask: u32,
    gateway: u32,
    dns: [u32; 2],
    rx_packets: u64,
    rx_bytes: u64,
    tx_packets: u64,
    tx_bytes: u64,
    rx_dropped: u32,
    tx_dropped: u32,
    ssid: [u8; 33],
    rssi: i8,
    channel: u8,
    security: u8,
    link_mbps: u32,
}
// struct net_info of include/netinfo.h, which asserts the same size. The system writes the whole struct.
const _: () = assert!(core::mem::size_of::<NetInfo>() == 152);
const NET_COUNTERS: u32 = 8;
const NET_DEFAULT: u32 = 16;

extern "C" {
    fn vfs_open(path: *const c_char, flags: c_int) -> c_int;
    fn vfs_read(fd: c_int, buf: *mut c_void, n: u32) -> c_int;
    fn vfs_close(fd: c_int) -> c_int;
    /// Returns -1 when there is no such interface. Called directly (not through `net::interfaces`,
    /// which builds strings) so that sampling does not allocate.
    fn net_info(index: c_int, out: *mut NetInfo) -> c_int;
    /// The number of this task, as in `/proc/tasks`.
    fn getpid() -> c_int;
}

/// Read a /proc file into `buf` without allocating. `path` ends with a NUL byte.
fn read_file<'a>(path: &[u8], buf: &'a mut [u8]) -> &'a str {
    let n = read_bytes(path, buf);
    core::str::from_utf8(&buf[..n]).unwrap_or("")
}

/// The same, as the number of bytes read into `buf`.
fn read_bytes(path: &[u8], buf: &mut [u8]) -> usize {
    let fd = unsafe { vfs_open(path.as_ptr() as *const c_char, 1) };
    if fd < 0 {
        return 0;
    }
    let mut n = 0;
    while n < buf.len() {
        let r = unsafe { vfs_read(fd, buf[n..].as_mut_ptr() as *mut c_void, (buf.len() - n) as u32) };
        if r <= 0 {
            break;
        }
        n += r as usize;
    }
    unsafe { vfs_close(fd) };
    n
}

// ---------------------------------------------------------------------------------------------- data

const SAMPLE_MS: u32 = 1000;
const HIST: usize = 120; // samples kept per graph (two minutes)
// Room to start with, not a limit: the task list and the file buffer grow to whatever the kernel lists.
const TASKS_ROOM: usize = 64;
const PROC_BUF: usize = 16 * 1024;
const MAX_CORES: usize = 32; // as MAX_CPUS of the PC kernel (soc/qemu-pc/soc.mk); further cores are not shown
/// PROVISIONAL: per-core CPU times, a file the multi-core kernel is expected to add. Neither the name nor
/// the format is final (see `Stats::sample_cpu`). While the file does not exist, /proc/uptime is used.
const CPU_STAT_PATH: &[u8] = b"/proc/cpus\0";
const DISK_EVERY: u32 = 30; // samples between disk samples (the file system walks its blocks to count them)

/// Fixed ring of samples, oldest first when read through `get`.
#[derive(Clone, Copy)]
struct Ring<T> {
    v: [T; HIST],
    n: usize,
    head: usize,
}

impl<T: Copy> Ring<T> {
    const fn new(zero: T) -> Ring<T> {
        Ring { v: [zero; HIST], n: 0, head: 0 }
    }
    fn push(&mut self, x: T) {
        self.v[self.head] = x;
        self.head = (self.head + 1) % HIST;
        self.n = (self.n + 1).min(HIST);
    }
    fn get(&self, i: usize) -> T {
        self.v[(self.head + HIST - self.n + i) % HIST]
    }
}

/// What a graph draws: percentages (0..=100).
type History = Ring<u8>;
const NO_HISTORY: History = Ring::new(0);
/// Byte rates of the network (bytes per second), scaled to percentages only when drawn.
type Rates = Ring<u32>;
const NO_RATES: Rates = Ring::new(0);

/// The received and sent rates as graph lines, both against the same scale: the highest rate either of them
/// shows (`taskmodel::rate_scale`).
fn rate_lines(rx: &Rates, tx: &Rates) -> [History; 2] {
    let scale = taskmodel::rate_scale((0..rx.n).map(|i| rx.get(i)).chain((0..tx.n).map(|i| tx.get(i))));
    [rx, tx].map(|rates| {
        let mut line = NO_HISTORY;
        (0..rates.n).for_each(|i| line.push(taskmodel::percent_of(rates.get(i), scale)));
        line
    })
}

/// The interface the Network panel shows.
struct Net {
    name: [u8; 8],
    rx: u64, // total bytes
    tx: u64,
    rx_rate: u64, // bytes per second
    tx_rate: u64,
    link_mbps: u32,
}

impl Net {
    fn name(&self) -> &str {
        let n = self.name.iter().position(|&b| b == 0).unwrap_or(self.name.len());
        core::str::from_utf8(&self.name[..n]).unwrap_or("?")
    }
    /// Share of the link's speed in use; 0 when the driver does not report the speed.
    fn load(&self) -> i32 {
        if self.link_mbps == 0 {
            return 0;
        }
        ((self.rx_rate + self.tx_rate) * 8 / (self.link_mbps as u64 * 10_000)).min(100) as i32
    }
}

struct Stats {
    // CPU: one series per core the kernel reports usage for
    cores: usize,
    cpu: [History; MAX_CORES],
    cpu_pct: [u32; MAX_CORES],
    core_last: [(u64, u64); MAX_CORES], // busy and idle microseconds at the previous sample (per-core source)
    core_primed: usize,                 // cores that have a previous sample
    uptime_s: u32,
    last_up_cs: u64,
    last_idle_cs: u64,
    // memory
    mem: History,
    mem_total_kb: u32,
    mem_used_kb: u32,
    /// The file cache (`Cached`). Data not yet written to disk is also part of `mem_used_kb`.
    mem_cache_kb: u32,
    // disk, sampled only while it is shown (None: no mounted file system)
    disk: Option<(u64, u64)>, // total, used bytes
    disk_age: u32,
    // network (None: no interface with counters)
    net: Option<Net>,
    net_rx: Rates, // of the interface in `net`
    net_tx: Rates,
    // processes: every task of the last sample
    tasks: Vec<Task>,
    ntasks: usize,
    prev: Vec<Task>, // the tasks of the sample before
    nprev: usize,
    buf: Vec<u8>,
}

/// "12.34" -> 1234
fn parse_centis(s: &str) -> u64 {
    let mut it = s.split('.');
    let a: u64 = it.next().and_then(|x| x.parse().ok()).unwrap_or(0);
    let b: u64 = it.next().and_then(|x| x.parse().ok()).unwrap_or(0);
    a * 100 + b
}

fn kb_of(text: &str, key: &str) -> u32 {
    let line = text.lines().find(|l| l.starts_with(key));
    line.and_then(|l| l.split_ascii_whitespace().nth(1)).and_then(|x| x.parse().ok()).unwrap_or(0)
}

/// Read a whole /proc file, making `buf` larger until it fits. Nothing is allocated once it is large enough.
fn read_whole<'a>(path: &[u8], buf: &'a mut Vec<u8>) -> &'a str {
    while read_bytes(path, buf) == buf.len() {
        let larger = buf.len() * 2;
        buf.resize(larger, 0);
    }
    read_file(path, buf)
}

/// Read the task list and what is known about the processes into `out`, which grows to hold every task.
fn read_tasks(buf: &mut Vec<u8>, out: &mut Vec<Task>) -> usize {
    let text = read_whole(b"/proc/tasks\0", buf);
    let lines = text.lines().count();
    if lines > out.len() {
        out.resize(lines, Task::EMPTY);
    }
    let n = taskmodel::parse_tasks(text, out);
    taskmodel::merge_procs(read_whole(b"/proc/procs\0", buf), &mut out[..n]);
    n
}

impl Stats {
    fn new() -> Stats {
        Stats {
            cores: 1,
            cpu: [NO_HISTORY; MAX_CORES],
            cpu_pct: [0; MAX_CORES],
            core_last: [(0, 0); MAX_CORES],
            core_primed: 0,
            uptime_s: 0,
            last_up_cs: 0,
            last_idle_cs: 0,
            mem: NO_HISTORY,
            mem_total_kb: 0,
            mem_used_kb: 0,
            mem_cache_kb: 0,
            disk: None,
            disk_age: DISK_EVERY,
            net: None,
            net_rx: NO_RATES,
            net_tx: NO_RATES,
            tasks: alloc::vec![Task::EMPTY; TASKS_ROOM],
            ntasks: 0,
            prev: alloc::vec![Task::EMPTY; TASKS_ROOM],
            nprev: 0,
            buf: alloc::vec![0; PROC_BUF],
        }
    }

    fn mem_pct(&self) -> u32 {
        if self.mem_total_kb > 0 { (self.mem_used_kb as u64 * 100 / self.mem_total_kb as u64) as u32 } else { 0 }
    }

    /// The task that has `pid` right now, read from the kernel without touching the sampled statistics.
    fn task_now(&mut self, pid: i32) -> Option<Task> {
        let mut now = alloc::vec![Task::EMPTY; TASKS_ROOM];
        let n = read_tasks(&mut self.buf, &mut now);
        now[..n].iter().find(|t| t.pid == pid).copied()
    }

    /// CPU use per core since the previous sample: sets `cores` and `cpu_pct` and adds to the histories.
    /// The only place that knows where the figures come from:
    ///
    /// - CPU_STAT_PATH, when it exists: one line per core, `cpuN busy_us idle_us` (microseconds since boot,
    ///   only ever growing). Lines are taken in order; other lines and further columns are ignored.
    /// - otherwise /proc/uptime, which has one idle counter for the whole machine: one core. `d_up` and
    ///   `d_idle` are its uptime and idle time gained since the previous sample (any unit).
    fn sample_cpu(&mut self, first: bool, d_up: u64, d_idle: u64) {
        let text = read_file(CPU_STAT_PATH, &mut self.buf);
        let mut n = 0;
        for l in text.lines() {
            let mut f = l.split_ascii_whitespace();
            let is_core = f.next().and_then(|x| x.strip_prefix("cpu")).is_some_and(|x| x.parse::<u32>().is_ok());
            let times = (f.next().and_then(|x| x.parse::<u64>().ok()), f.next().and_then(|x| x.parse::<u64>().ok()));
            let (true, (Some(busy), Some(idle))) = (is_core, times) else { continue };
            if n == MAX_CORES {
                break;
            }
            if n < self.core_primed {
                let (last_busy, last_idle) = self.core_last[n];
                let (d_busy, d_idle) = (busy.saturating_sub(last_busy), idle.saturating_sub(last_idle));
                self.cpu_pct[n] = (d_busy * 100 / (d_busy + d_idle).max(1)) as u32;
                self.cpu[n].push(self.cpu_pct[n].min(100) as u8);
            }
            self.core_last[n] = (busy, idle);
            n += 1;
        }
        self.core_primed = n;
        if n == 0 {
            n = 1;
            if !first {
                self.cpu_pct[0] = 100 - (d_idle * 100 / d_up).min(100) as u32;
                self.cpu[0].push(self.cpu_pct[0].min(100) as u8);
            }
        }
        self.cores = n;
    }

    /// Take one sample of everything. `elapsed_ms` is the time since the previous sample.
    fn sample(&mut self, elapsed_ms: u32, with_disk: bool) {
        let up = read_file(b"/proc/uptime\0", &mut self.buf);
        let mut it = up.split_ascii_whitespace();
        let up_cs = it.next().map(parse_centis).unwrap_or(0);
        let idle_cs = it.next().map(parse_centis).unwrap_or(0);
        let first = self.last_up_cs == 0;
        let d_up = up_cs.saturating_sub(self.last_up_cs).max(1);
        let d_idle = idle_cs.saturating_sub(self.last_idle_cs);
        self.last_up_cs = up_cs;
        self.last_idle_cs = idle_cs;
        self.uptime_s = (up_cs / 100) as u32;
        self.sample_cpu(first, d_up, d_idle);
        self.sample_tasks(first, d_up * self.cores as u64);

        let mem = read_file(b"/proc/meminfo\0", &mut self.buf);
        self.mem_total_kb = kb_of(mem, "MemTotal");
        self.mem_used_kb = kb_of(mem, "MemUsed");
        self.mem_cache_kb = kb_of(mem, "Cached");
        if !first {
            let pct = self.mem_pct();
            self.mem.push(pct.min(100) as u8);
        }

        if with_disk {
            self.disk_age += 1;
            if self.disk_age >= DISK_EVERY {
                self.disk_age = 0;
                self.disk = fs::disk_usage().filter(|&(total, _)| total > 0);
            }
        }
        self.sample_net(elapsed_ms);
    }

    /// The tasks with their CPU figures. `d_all` is the CPU time of all cores since the previous sample, in
    /// hundredths of a second: a task's share of it is what it shows, so the rows add up to about the CPU
    /// meters' average, not to 100.
    fn sample_tasks(&mut self, first: bool, d_all: u64) {
        core::mem::swap(&mut self.tasks, &mut self.prev);
        self.nprev = self.ntasks;
        self.ntasks = read_tasks(&mut self.buf, &mut self.tasks);
        for t in &mut self.tasks[..self.ntasks] {
            // a PID whose run time went backwards is a new task in a reused slot
            let before = self.prev[..self.nprev].iter().find(|p| p.same_task(t) && p.runtime_ms <= t.runtime_ms);
            t.cpu_x10 = match before {
                Some(b) if !first => (((t.runtime_ms - b.runtime_ms) as u64 * 100 / d_all) as u32).min(1000),
                _ => 0,
            };
            t.quiet = match before {
                // Active: it used CPU time, or holds the CPU now (T_RUNNING). T_READY alone does not count:
                // a service that wakes for an instant every second would never leave the list.
                _ if t.cpu_x10 > 0 || t.state == 3 => 0,
                Some(b) => b.quiet.saturating_add(1).min(LINGER),
                None if first => LINGER, // at start-up nothing is known to have been active
                None => 0,               // a new task
            };
        }
    }

    /// The interface with the default route, or else the first one that keeps counters.
    fn sample_net(&mut self, elapsed_ms: u32) {
        let mut chosen: Option<Net> = None;
        for i in 0..8 {
            let mut info: NetInfo = unsafe { core::mem::zeroed() };
            if unsafe { net_info(i, &mut info) } < 0 {
                break;
            }
            if info.flags & NET_COUNTERS != 0 && (chosen.is_none() || info.flags & NET_DEFAULT != 0) {
                chosen = Some(Net {
                    name: info.name,
                    rx: info.rx_bytes,
                    tx: info.tx_bytes,
                    rx_rate: 0,
                    tx_rate: 0,
                    link_mbps: info.link_mbps,
                });
            }
        }
        match (&self.net, &mut chosen) {
            (Some(a), Some(b)) if a.name == b.name => {
                if elapsed_ms > 0 {
                    let per_s = |now: u64, before: u64| now.saturating_sub(before) * 1000 / elapsed_ms as u64;
                    (b.rx_rate, b.tx_rate) = (per_s(b.rx, a.rx), per_s(b.tx, a.tx));
                    self.net_rx.push(b.rx_rate.min(u32::MAX as u64) as u32);
                    self.net_tx.push(b.tx_rate.min(u32::MAX as u64) as u32);
                }
            }
            _ => (self.net_rx, self.net_tx) = (NO_RATES, NO_RATES), // another interface, or none
        }
        self.net = chosen;
    }
}

// ---------------------------------------------------------------------------------------------- app

/// The columns of the process table, in the design's order.
#[derive(Clone, Copy, PartialEq)]
enum Col {
    Pid,
    Name,
    Cpu,
    Mem,
}
/// Column, title, width, right-aligned.
const COLS: [(Col, &str, i32, bool); 4] = [
    (Col::Pid, "PID", tokens::DS_TASKMGR_PID_W, false),
    (Col::Name, "Name", FILL, false),
    (Col::Cpu, "CPU%", tokens::DS_TASKMGR_CPU_W, true),
    (Col::Mem, "Memory", tokens::DS_TASKMGR_MEM_W, true),
];

/// How long a failure stays in the footer.
const ERROR_MS: u32 = 4000;

struct App {
    own_pid: i32,
    st: Stats,
    sampled_at: u32,
    // process table
    order: Vec<usize>,      // the listed tasks (indexes into `st.tasks`) in display order
    rows: Vec<Vec<String>>, // their cells
    stale: bool,            // `order` and `rows` must be built again
    show_all: bool,         // false: background tasks that are asleep are left out (`Task::listed`)
    sort: Col,
    ascending: bool,
    sort_chosen: bool, // the user picked the order: only then the header shows a sort mark
    selected: Option<i32>, // PID
    /// History graphs and disk usage (context menu).
    details: bool,
    /// The task the "End task?" dialog asks about, as it was when the dialog opened. The dialog names and
    /// ends this task whatever happens to the selection or the list meanwhile.
    confirm: Option<Task>,
    /// Where the context menu is open.
    menu: Option<(i32, i32)>,
    /// Why the last End task failed, shown in the footer until the given time.
    error: Option<(String, u32)>,
}

impl App {
    fn new() -> App {
        let mut st = Stats::new();
        st.sample(0, false);
        App {
            own_pid: unsafe { getpid() },
            st,
            sampled_at: sys::now_ms(),
            order: Vec::new(),
            rows: Vec::new(),
            stale: true,
            show_all: false,
            sort: Col::Cpu,
            ascending: false,
            sort_chosen: false,
            selected: None,
            details: false,
            confirm: None,
            menu: None,
            error: None,
        }
    }

    fn sample(&mut self, now: u32) {
        let elapsed = now.wrapping_sub(self.sampled_at);
        self.sampled_at = now;
        self.st.sample(elapsed, self.details);
        if self.selected.is_some() && self.selected_task().is_none() {
            self.selected = None; // the selected task ended
        }
        self.stale = true;
    }

    fn selected_task(&self) -> Option<Task> {
        let pid = self.selected?;
        self.st.tasks[..self.st.ntasks].iter().find(|t| t.pid == pid).copied()
    }

    fn selected_row(&self) -> Option<usize> {
        let pid = self.selected?;
        self.order.iter().position(|&i| self.st.tasks[i].pid == pid)
    }

    /// The task End task would act on.
    fn endable(&self) -> Option<Task> {
        self.selected_task().filter(|t| !t.protected(self.own_pid))
    }

    fn build_rows(&mut self) {
        let asked = self.confirm.map(|t| t.pid);
        let (tasks, show_all, selected) = (&self.st.tasks, self.show_all, self.selected);
        self.order.clear();
        self.order.extend((0..self.st.ntasks).filter(|&i| {
            let t = &tasks[i];
            t.listed(show_all, selected == Some(t.pid) || asked == Some(t.pid))
        }));
        let (sort, ascending) = (self.sort, self.ascending);
        self.order.sort_unstable_by(|&a, &b| {
            let (a, b) = (&tasks[a], &tasks[b]);
            let o = match sort {
                Col::Pid => a.pid.cmp(&b.pid),
                Col::Name => a.name().cmp(b.name()),
                Col::Cpu => a.cpu_x10.cmp(&b.cpu_x10),
                Col::Mem => a.memory_kb.cmp(&b.memory_kb),
            };
            (if ascending { o } else { o.reverse() }).then(a.pid.cmp(&b.pid))
        });
        self.rows = self.order.iter().map(|&i| row_of(&tasks[i])).collect();
        self.stale = false;
    }

    fn set_sort(&mut self, col: Col) {
        if self.sort_chosen && self.sort == col {
            self.ascending = !self.ascending;
        } else {
            self.sort = col;
            self.ascending = matches!(col, Col::Pid | Col::Name);
        }
        self.sort_chosen = true;
        self.stale = true;
    }

    fn toggle_all(&mut self) {
        self.show_all = !self.show_all;
        self.stale = true;
    }

    fn toggle_details(&mut self) {
        self.details = !self.details;
        if self.details {
            // the disk is read at once, not only at the next turn of its long period
            self.st.disk = fs::disk_usage().filter(|&(total, _)| total > 0);
            self.st.disk_age = 0;
        }
    }

    fn ask_end(&mut self) {
        if let Some(t) = self.endable() {
            self.confirm = Some(t);
        }
    }

    /// End the task the dialog asked about. Looks at the kernel's task list first: if the task ended while
    /// the dialog was open (its PID is gone, or now belongs to another task), nothing is killed. A refusal
    /// by the kernel is shown; success is shown by the row being gone at the next sample.
    fn end_task(&mut self, asked: Task) {
        if let Some(t) = self.st.task_now(asked.pid) {
            if t.same_task(&asked) && !t.protected(self.own_pid) {
                if let Err(why) = sys::end_task(t.pid, t.serial) {
                    let until = sys::now_ms().wrapping_add(ERROR_MS);
                    self.error = Some((format!("Could not end {}: {}", t.name(), why), until));
                }
            }
        }
        if self.selected == Some(asked.pid) {
            self.selected = None;
            self.stale = true;
        }
    }
}

/// The cells of a task's row, as `COLS`.
fn row_of(t: &Task) -> Vec<String> {
    let mut memory = String::new();
    let _ = taskmodel::write_memory(&mut memory, t.memory_kb);
    alloc::vec![
        t.pid.to_string(),
        String::from(t.name()),
        format!("{}.{}", t.cpu_x10 / 10, t.cpu_x10 % 10),
        memory
    ]
}

// ---------------------------------------------------------------------------------------------- view

/// Height of a titled panel around `content` pixels, as `Ui::group` draws it (the title rises above it).
fn panel_h(content: i32) -> i32 {
    content + panel_frame()
}

fn panel_frame() -> i32 {
    font_height(Font::Small) / 2 + theme::PANEL_PAD_TOP + theme::PANEL_PAD_BOTTOM + 2 * theme::BORDER
}

/// Room between a panel and the title of the next one.
const PANEL_LEAD: i32 = theme::SP2 + theme::BORDER;

/// A titled panel around `content` pixels of rows.
fn panel(ui: &mut Ui, title: &str, content: i32, f: impl FnOnce(&mut Ui)) {
    ui.spacer(PANEL_LEAD);
    ui.group(title, panel_h(content), f);
}

/// Two columns of equal width with `theme::SP4` between them.
fn halves(ui: &mut Ui, left: impl FnOnce(&mut Ui), right: impl FnOnce(&mut Ui)) {
    let half = (ui.width_available() - theme::SP4) / 2;
    ui.columns(half + theme::SP4, |ui| ui.columns(half, left, |_| {}), right);
}

/// The color of the graph line of series `i`: the series color in the dark theme. On the light background some
/// of those hardly show (yellow), so the light theme draws with the darker text color of the same accent.
fn line_color(i: usize) -> Color {
    if theme::is_dark() {
        return theme::series(i);
    }
    [theme::text_teal(), theme::text_yellow(), theme::text_pink(), theme::text_green(), theme::text_blue()][i % 5]
}

/// History graphs: one line per series, newest sample at the right edge, `HIST` samples across.
fn line_graph(ui: &mut Ui, height: i32, series: &[(&History, Color)]) {
    let w = ui.width_available();
    let r = ui.place(w, height);
    let s = ui.canvas();
    s.clip(r.x, r.y, r.w, r.h);
    s.fill(r.x, r.y + r.h - theme::BORDER, r.w, theme::BORDER, theme::line());
    for &(history, color) in series {
        draw_line(s, r, history, color);
    }
    s.clip_reset();
}

fn draw_line(s: &mut Surface, r: Rect, history: &History, color: Color) {
    let mut before: Option<(i32, i32)> = None;
    for i in 0..history.n {
        let x = r.x + r.w - 1 - ((history.n - 1 - i) as i32 * (r.w - 1)) / (HIST as i32 - 1);
        let y = r.y + r.h - 2 * theme::BORDER - history.get(i) as i32 * (r.h - 3 * theme::BORDER) / 100;
        if let Some((px, py)) = before {
            s.line(px, py, x, y, theme::BORDER, color);
        }
        before = Some((x, y));
    }
}

fn meter(ui: &mut Ui, label: &str, percent: i32, value: &str, color: Color) {
    ui.meter_columns(tokens::DS_TASKMGR_METER_LABEL_W, theme::DENSE_ROW_H, label, percent, value, color);
}

/// Columns and rows of the core meters. More cores than the design's four share the panel in two columns, and
/// those that need more than `CORE_ROWS` rows there in four.
fn core_grid(cores: usize) -> (usize, usize) {
    let columns = if cores > 2 * CORE_ROWS { 4 } else if cores > 4 { 2 } else { 1 };
    (columns, cores.div_ceil(columns))
}

/// Rows of core meters that fit the design's window together with the details; the window opens higher for more.
const CORE_ROWS: usize = 6;

/// A core's meter where four share a row: a short bar, and room for "100%" only.
fn small_meter(ui: &mut Ui, label: &str, percent: i32, color: Color) {
    let r = ui.place(ui.width_available(), theme::DENSE_ROW_H);
    let (text_y, bar_y) = (r.y + (r.h - font_height(Font::Body)) / 2, r.y + (r.h - theme::METER_H) / 2);
    let value = format!("{}%", percent);
    let bar_x = r.x + tokens::DS_TASKMGR_METER_LABEL_W + theme::SP2;
    let bar_w = (r.x + r.w - text_width(Font::Body, "100%") - theme::SP2 - bar_x).max(0);
    let s = ui.canvas();
    s.text(Font::Body, r.x, text_y, label, theme::fg());
    s.fill(bar_x, bar_y, bar_w, theme::METER_H, theme::bar_bg());
    s.fill(bar_x, bar_y, (bar_w * percent.clamp(0, 100) + 50) / 100, theme::METER_H, color);
    s.text(Font::Body, r.x + r.w - text_width(Font::Body, &value), text_y, &value, theme::text2());
}

impl App {
    fn cpu_panel(&self, ui: &mut Ui) {
        let st = &self.st;
        let cores = st.cores;
        let (columns, lines) = core_grid(cores);
        let graph_h = if self.details { tokens::DS_TASKMGR_GRAPH_H } else { 0 };
        let core = |ui: &mut Ui, i: usize| {
            let (label, pct) = (format!("CPU{}", i), st.cpu_pct[i]);
            if columns == 4 {
                small_meter(ui, &label, pct as i32, theme::series(i));
            } else {
                meter(ui, &label, pct as i32, &format!("{}%", pct), theme::series(i));
            }
        };
        let column = |ui: &mut Ui, c: usize| (c * lines..((c + 1) * lines).min(cores)).for_each(|i| core(ui, i));
        panel(ui, "CPU Usage", lines as i32 * theme::DENSE_ROW_H + graph_h, |ui| {
            match columns {
                4 => halves(
                    ui,
                    |ui| halves(ui, |ui| column(ui, 0), |ui| column(ui, 1)),
                    |ui| halves(ui, |ui| column(ui, 2), |ui| column(ui, 3)),
                ),
                2 => halves(ui, |ui| column(ui, 0), |ui| column(ui, 1)),
                _ => column(ui, 0),
            }
            if graph_h > 0 {
                let series: Vec<(&History, Color)> = (0..cores).map(|i| (&st.cpu[i], line_color(i))).collect();
                line_graph(ui, graph_h, &series);
            }
        });
    }

    /// Memory and, when an interface keeps counters, Network beside it.
    fn memory_and_network(&self, ui: &mut Ui) {
        let st = &self.st;
        let graph_h = if self.details { tokens::DS_TASKMGR_GRAPH_H } else { 0 };
        let content = theme::DENSE_ROW_H + graph_h;
        let memory = |ui: &mut Ui| {
            let mut value = String::new();
            let _ = taskmodel::write_usage(&mut value, st.mem_used_kb, st.mem_total_kb);
            let title = if st.mem_cache_kb >= 1024 {
                format!("Memory ({} cache)", size::short(st.mem_cache_kb as u64 * 1024))
            } else {
                String::from("Memory")
            };
            panel(ui, &title, content, |ui| {
                meter(ui, "Main", st.mem_pct() as i32, &value, theme::yellow());
                if graph_h > 0 {
                    line_graph(ui, graph_h, &[(&st.mem, line_color(1))]); // yellow, as the meter
                }
            });
        };
        let Some(net) = &st.net else { return memory(ui) };
        halves(ui, memory, |ui| {
            let mut value = String::new();
            let _ = taskmodel::write_rate(&mut value, net.rx_rate);
            value.push('/');
            let _ = taskmodel::write_rate(&mut value, net.tx_rate);
            panel(ui, "Network", content, |ui| {
                meter(ui, net.name(), net.load(), &value, theme::blue());
                if graph_h > 0 {
                    let [rx, tx] = rate_lines(&st.net_rx, &st.net_tx);
                    // received in blue, as the meter; sent in green
                    line_graph(ui, graph_h, &[(&rx, line_color(4)), (&tx, line_color(3))]);
                }
            });
        });
    }

    fn disk_panel(&self, ui: &mut Ui) {
        let Some((total, used)) = self.st.disk.filter(|_| self.details) else { return };
        let mut value = String::new();
        let _ = taskmodel::write_usage(&mut value, (used / 1024) as u32, (total / 1024) as u32);
        // the system disk, named as in Files and System Settings; its label is wider than the other meters'
        const LABEL: &str = "System";
        let label_w = text_width(Font::Body, LABEL).max(tokens::DS_TASKMGR_METER_LABEL_W);
        panel(ui, "Disk", theme::DENSE_ROW_H, |ui| {
            let percent = (used * 100 / total) as i32;
            ui.meter_columns(label_w, theme::DENSE_ROW_H, LABEL, percent, &value, theme::pink());
        });
    }

    /// The process table fills what is left above the footer.
    fn process_panel(&mut self, ui: &mut Ui) {
        let below = theme::PAD_Y + theme::CTRL_H + theme::SP2;
        let outer = ui.height_available() - PANEL_LEAD - font_height(Font::Small) / 2 - below;
        let content = (outer - panel_frame()).max(2 * theme::DENSE_ROW_H + theme::BORDER);
        if self.stale {
            self.build_rows();
        }
        let title = format!("Processes ({})", self.rows.len());
        let cols = COLS.map(|c| (c.1, c.2, c.3));
        let sort = self.sort_chosen.then(|| (COLS.iter().position(|c| c.0 == self.sort).unwrap_or(0), !self.ascending));
        let mut row = self.selected_row();
        let mut event = TableEvent::None;
        let rows = &self.rows;
        if !ui.has_focus() {
            ui.autofocus(); // the arrow keys move in the list from the start
        }
        panel(ui, &title, content, |ui| event = ui.table_dense(&cols, rows, &mut row, sort, content));
        let picked = row.and_then(|r| self.order.get(r)).map(|&i| self.st.tasks[i].pid);
        match event {
            TableEvent::Header(i) => self.set_sort(COLS[i].0),
            TableEvent::Key(_) | TableEvent::Char(_) => {}
            _ if picked != self.selected => {
                self.selected = picked;
                self.stale = true;
                ui.request_frame(); // the End task button was drawn for the old selection
            }
            _ => {}
        }
    }

    /// Uptime (or why End task failed) at the left, End task at the right.
    fn footer(&mut self, ui: &mut Ui) {
        ui.spacer(theme::SP2);
        let (text, color) = match &self.error {
            Some((why, _)) => (why.clone(), theme::text_red()),
            None => {
                let up = self.st.uptime_s;
                (format!("Uptime {:02}:{:02}:{:02}", up / 3600, up / 60 % 60, up % 60), theme::text2())
            }
        };
        const END: &str = "End task";
        let button_w = text_width(Font::Small, END) + 2 * (tokens::DS_BTN_PAD + theme::BORDER);
        let enabled = self.endable().is_some();
        let mut pressed = false;
        ui.row(|ui| {
            // a place of no size gives the row's middle
            let at = ui.place(0, 0);
            let room = ui.width_available() - button_w - theme::LABEL_GAP;
            let shown = ui::fit_text(Font::Small, &text, room);
            ui.canvas().text(Font::Small, at.x, at.y - font_height(Font::Small) / 2, &shown, color);
            ui.push_right(button_w);
            pressed = ui.danger_button_enabled(END, enabled);
        });
        if pressed {
            self.ask_end();
            ui.request_frame(); // the dialog is drawn after the frame that asked for it
        }
    }

    /// The keys the app handles itself, and the right click that opens the context menu.
    fn commands(&mut self, ui: &mut Ui) {
        // no window menus: the design has none; this also removes the strip the toolkit would add
        ui.menubar("Task Manager", &[]);
        if ui.ctrl_key('w') {
            ui.request_close();
        }
        if ui.ctrl_key('r') {
            self.sample(sys::now_ms());
        }
        if ui.modal_open() || self.confirm.is_some() {
            return;
        }
        if matches!(ui.char_typed(), Some('a' | 'A')) {
            self.toggle_all();
        }
        match ui.key_pressed().map(|k| k.code) {
            Some(key::DELETE) => self.ask_end(),
            Some(key::ESC) => {
                self.selected = None;
                self.stale = true;
            }
            _ => {}
        }
    }

    /// The context menu: what the design's screen has no control for. Drawn over everything else.
    fn context_menu(&mut self, ui: &mut Ui) {
        if ui.clicked_right() && self.confirm.is_none() {
            self.menu = Some(ui.mouse);
        }
        let Some((x, y)) = self.menu else { return };
        let end = if self.endable().is_some() { "End task" } else { "!End task" };
        let all = if self.show_all { "Show active tasks only" } else { "Show all tasks" };
        let details = if self.details { "Hide details" } else { "Show details" };
        let Some(choice) = ui.popup_menu(x, y, &[end, "-", all, details]) else { return };
        self.menu = None;
        match choice {
            Some(0) => self.ask_end(),
            Some(2) => self.toggle_all(),
            Some(3) => self.toggle_details(),
            _ => {}
        }
        ui.request_frame();
    }

    fn dialog(&mut self, ui: &mut Ui) {
        let Some(asked) = self.confirm else { return };
        let message = format!("{} (PID {}) loses unsaved work.", asked.name(), asked.pid);
        // a danger dialog starts on Cancel: Enter and Esc both cancel
        let Some(button) = ui.dialog_danger("End task?", &message, &["Cancel", "End task"]) else { return };
        self.confirm = None;
        if button == 1 {
            self.end_task(asked);
        }
        self.stale = true;
        ui.request_frame();
    }

    fn frame(&mut self, ui: &mut Ui) {
        let now = sys::now_ms();
        if now.wrapping_sub(self.sampled_at) >= SAMPLE_MS {
            self.sample(now);
        }
        if self.error.as_ref().is_some_and(|e| now.wrapping_sub(e.1) < u32::MAX / 2) {
            self.error = None;
        }
        // figures change on their own: ask for the frame of the next sample
        ui.request_frame_in(SAMPLE_MS.saturating_sub(now.wrapping_sub(self.sampled_at)));
        self.commands(ui);

        ui.edge_to_edge();
        let inner = ui.w - 2 * theme::PAD_X;
        ui.columns(
            theme::PAD_X,
            |_| {},
            |ui| {
                ui.columns(
                    inner,
                    |ui| {
                        self.cpu_panel(ui);
                        self.memory_and_network(ui);
                        self.disk_panel(ui);
                        self.process_panel(ui);
                        self.footer(ui);
                    },
                    |_| {},
                )
            },
        );
        self.context_menu(ui);
        self.dialog(ui);
    }
}

/// Entry point of the `taskmgr` command: open the window and run until it is closed.
pub fn main(_args: Vec<String>) {
    let mut app = App::new();
    // the design's window is TASKMGR_W x TASKMGR_H as drawn: the display server adds the title bar with the
    // line under it and the borders above and below to the height asked for
    let more = core_grid(app.st.cores).1.saturating_sub(CORE_ROWS) as i32 * theme::DENSE_ROW_H;
    let height = tokens::DS_TASKMGR_H - tokens::DS_TITLE_H - 2 * theme::BORDER + more;
    ui::run("Task Manager", tokens::DS_TASKMGR_W, height, |ui| app.frame(ui));
}
