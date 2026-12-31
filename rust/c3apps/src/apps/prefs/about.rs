//! About: the system and the machine it runs on. What the rows say is in about_rules.rs; this file reads the
//! facts and draws them.
use super::about_rules::{self as rules, Facts, Row};
use pkgcore::update;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::disks::{self, Bus};
use meokit::fs;
use meokit::gfx::{font_height, text_width, Font};
use meokit::net::{self, Kind};
use meokit::sys;
use meokit::ui::{fit_text, theme, Ui};

/// The head of the page: the logo tile, and beside it the name and a line under it.
const TILE: i32 = 48;
const LOGO: i32 = 28;
const HEAD_H: i32 = 56;
const TEXT_GAP: i32 = 12;
/// The line box of the name and of the line under it overlap by this much, so that the two read as one block.
const HEAD_OVERLAP: i32 = 2;
/// The bar under the row of the system disk, and the space below it.
const BAR_H: i32 = 4;
const BAR_SPACE: i32 = 4;
const COPY_W: i32 = 106;
const REFRESH_MS: u32 = 1000;
/// How long the button says "Copied".
const COPIED_MS: u32 = 2000;

extern "C" {
    fn win_screen_size(w: *mut i32, h: *mut i32);
}

/// What the page keeps between frames.
#[derive(Default)]
pub struct State {
    /// The facts, and when they were read.
    facts: Option<(u32, Facts)>,
    copied_at: Option<u32>,
}

impl State {
    /// Forget what was read: the page is no longer shown.
    pub fn leave(&mut self) {
        *self = State::default();
    }
}

/// The value of the first "key: value" line of a /proc file.
fn proc_value(text: &str, key: &str) -> Option<String> {
    let line = text.lines().find(|l| l.starts_with(key))?;
    let value = line.split_once(':')?.1.trim();
    (!value.is_empty()).then(|| String::from(value))
}

/// A number of KiB from /proc/meminfo, in bytes.
fn memory_value(text: &str, key: &str) -> Option<u64> {
    proc_value(text, key)?.split_whitespace().next()?.parse::<u64>().ok().map(|kib| kib * 1024)
}

/// The model of a disk, or the kind of disk where it has none.
fn disk_name(disk: &disks::Disk) -> String {
    // USB sticks pad their vendor and product names with spaces
    let model = disk.model.split_whitespace().collect::<Vec<_>>().join(" ");
    if !model.is_empty() {
        return model;
    }
    let bus = match disk.bus {
        Bus::Usb => "USB",
        Bus::Nvme => "NVMe",
        Bus::Sata => "SATA",
        Bus::Virtio => "Virtio",
    };
    format!("{} disk", bus)
}

fn read() -> Facts {
    let mut f = Facts::default();
    if let Ok(text) = fs::read_to_string("/proc/version") {
        (f.version, f.build) = rules::parse_version(&text);
    }
    if let Ok(cpu) = fs::read_to_string("/proc/cpuinfo") {
        // one block for each logical processor
        f.threads = cpu.lines().filter(|l| l.starts_with("processor")).count();
        f.processor = proc_value(&cpu, "model name");
        f.arch = proc_value(&cpu, "arch");
        f.mhz = proc_value(&cpu, "cpu MHz").and_then(|v| v.parse().ok());
    }
    if let Ok(mem) = fs::read_to_string("/proc/meminfo") {
        f.memory = memory_value(&mem, "MemUsed").zip(memory_value(&mem, "MemTotal"));
    }
    f.uptime_s = fs::read_to_string("/proc/uptime").ok().and_then(|t| t.split('.').next().and_then(|x| x.parse().ok()));
    let (mut w, mut h) = (0, 0);
    unsafe { win_screen_size(&mut w, &mut h) };
    f.screen = (w > 0 && h > 0).then_some((w, h));

    let volumes = disks::volumes();
    for d in disks::list() {
        let name = disk_name(&d);
        let mounted = volumes.iter().any(|v| v.disk == d.id);
        f.disks.push(rules::Disk { name, size: d.size, system: d.system, mounted });
    }
    f.root = fs::disk_usage().map(|(total, used)| (used, total));
    f.slot = update::running_slot();

    let interfaces = net::interfaces();
    let connected = |i: &&net::Interface| i.up && i.link;
    f.wired_mbps = interfaces.iter().filter(connected).find(|i| i.kind == Kind::Ethernet && i.link_mbps > 0).map(|i| i.link_mbps);
    let addressed = || interfaces.iter().filter(connected).filter(|i| i.has_address());
    f.address = addressed().find(|i| i.default_route).or_else(|| addressed().next()).map(|i| net::ip_text(i.ip));
    f
}

fn head(ui: &mut Ui) {
    let w = ui.width_available();
    let at = ui.place(w, HEAD_H);
    let tile_y = at.y + (HEAD_H - TILE) / 2;
    let text_x = at.x + TILE + TEXT_GAP;
    let text_h = font_height(Font::Large) + font_height(Font::Body) - HEAD_OVERLAP;
    let name_y = at.y + (HEAD_H - text_h) / 2;
    let s = ui.canvas();
    s.fill(at.x, tile_y, TILE, TILE, theme::pink());
    s.icon28("logo", at.x + (TILE - LOGO) / 2, tile_y + (TILE - LOGO) / 2, theme::on_accent());
    s.text(Font::Large, text_x, name_y, "MeoOS", theme::fg());
    let under = name_y + font_height(Font::Large) - HEAD_OVERLAP;
    s.text(Font::Body, text_x, under, "Free software, without any warranty.", theme::text2());
}

fn draw_row(ui: &mut Ui, row: &Row) {
    // a long name of a disk gives way to the value
    let room = ui.width_available() - text_width(Font::Body, &row.value) - theme::LABEL_GAP;
    let label = fit_text(Font::Body, &row.label, room);
    ui.value_row(&label, &row.value);
    if let Some(percent) = row.bar {
        let w = ui.width_available();
        let at = ui.place(w, BAR_H + BAR_SPACE);
        let s = ui.canvas();
        s.fill(at.x, at.y, at.w, BAR_H, theme::bar_bg());
        if percent > 0 {
            s.fill(at.x, at.y, (at.w * percent / 100).max(theme::BORDER), BAR_H, theme::pink());
        }
    }
}

pub fn page(ui: &mut Ui, st: &mut State) {
    let now = sys::now_ms();
    if st.facts.as_ref().is_none_or(|(at, _)| now.wrapping_sub(*at) >= REFRESH_MS) {
        st.facts = Some((now, read()));
    }
    let Some((_, facts)) = &st.facts else { return };

    head(ui);
    for panel in rules::panels(facts) {
        let bars = panel.rows.iter().filter(|r| r.bar.is_some()).count() as i32;
        let h = Ui::group_height(panel.rows.len() as i32) + bars * (BAR_H + BAR_SPACE);
        ui.section(panel.title, h, |ui| {
            for row in &panel.rows {
                draw_row(ui, row);
            }
        });
    }
    // at the bottom of the window, as a footer, or under the panels when they are taller
    ui.spacer((ui.height_available() - theme::CTRL_H).max(0));

    let copied = st.copied_at.is_some_and(|at| now.wrapping_sub(at) < COPIED_MS);
    let mut pressed = false;
    ui.row(|ui| {
        ui.push_right(COPY_W);
        pressed = ui.button_w(if copied { "Copied" } else { "Copy details" }, COPY_W, false, true);
    });
    if pressed && sys::clipboard_set(&rules::copy_text(facts)) {
        st.copied_at = Some(now);
        ui.request_frame();
    }
}
