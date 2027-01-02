//! Install the system onto a disk of its own (docs/system/installer-design.md). The person at the machine makes every
//! choice: nothing is preselected and nothing starts by itself. The kernel decides which disks can be written and
//! says what would be lost; this program only shows and asks.
//!
//! One window of a fixed size, laid out as a Mac's installer: the steps in a column on the left with the one
//! shown marked, the page's heading and its pane on the right, and under them Go Back and Continue.
#![no_std]
#![no_main]
extern crate alloc;

mod logo;

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::disks::{self, Disk, Part};
use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::size;
use meokit::sys::{self, AdminAnswer};
use meokit::ui::{self, key, theme, Rect, Ui};

/// The system's name and version, as the pages write them.
const NAME: &str = "MeoOS";
/// The version being installed ("0.4.0"): the third word of /proc/version, "MeoOS version 0.4.0 (gcc ...)", as the
/// About page reads it; empty when unreadable.
fn version() -> String {
    let text = meokit::fs::read_to_string("/proc/version").unwrap_or_default();
    text.split_whitespace().nth(2).map(String::from).unwrap_or_default()
}

const WINDOW_W: i32 = 640;
const WINDOW_H: i32 = 400;
/// The width inside the window's border, which everything is laid out in.
const W: i32 = WINDOW_W - 2;
const SIDE: i32 = 8;
/// The column of steps on the left, and the pages right of it: the heading, then the pane.
const STEPS_W: i32 = 168;
const PAD: i32 = 20;
const CX: i32 = STEPS_W + PAD;
const CW: i32 = W - CX - PAD;
const HEAD_Y: i32 = 18;
const PANE_Y: i32 = 46;
/// The button row under the pane.
const FOOT_H: i32 = 48;
const PANE_H: i32 = WINDOW_H - FOOT_H - PANE_Y;
/// Inside the pane: its margin, and the width left for its content.
const IN: i32 = 16;
const IX: i32 = CX + IN;
const IW: i32 = CW - 2 * IN;
/// The box of the confirmation: rows of this height, and the height of a line under it.
const ROW_H: i32 = 24;
const BOX_ROWS: i32 = 4;
const NOTE_H: i32 = 18;
const GAP: i32 = 6;
/// Between the icon of a row and its name.
const ICON_GAP: i32 = 8;
const SPACE: i32 = 8;
const BAR_H: i32 = 30;
const LINE_H: i32 = 24;
/// The rows of the list of disks.
const LIST_ROWS: i32 = 5;
/// Where the state column and the size column of the list of disks begin, from the list's left edge.
const SIZE_X: i32 = 214;
const STATE_X: i32 = 290;

/// The steps of the column on the left.
const STEPS: [&str; 5] = ["Introduction", "License", "Destination", "Installation", "Summary"];

#[derive(Clone, Copy, PartialEq)]
enum Page {
    Welcome,
    License,
    Choose,
    /// Disks are there, none of them can be taken.
    NeedsDisk,
    NoDisk,
    Confirm,
    Progress,
    Done,
    NotInstalled,
}

impl Page {
    /// Its step in the column on the left.
    fn step(self) -> usize {
        match self {
            Page::Welcome => 0,
            Page::License => 1,
            Page::Choose | Page::NeedsDisk | Page::NoDisk | Page::Confirm => 2,
            Page::Progress => 3,
            Page::Done | Page::NotInstalled => 4,
        }
    }
}

struct Entry {
    disk: Disk,
    parts: Vec<Part>,
    /// Why it cannot be written; `None`: it can.
    refused: Option<&'static str>,
    /// The name in the list: it ends with the end of the serial number.
    name: String,
    /// The smallest disk the installer takes, in bytes.
    least: u64,
}

struct State {
    page: Page,
    /// The page of the frame before: a new one starts without a focused control.
    shown: Page,
    disks: Vec<Entry>,
    selected: Option<usize>,
    /// What the confirmation shows of the chosen disk.
    report: Option<disks::Report>,
    /// Why the installation did not start or end.
    error: i32,
    /// The confirmation has been drawn once: its box of rows stays where the user scrolled it.
    drawn: bool,
    /// Something was written when the installation failed.
    written: bool,
    /// The consent is given: the next frame starts the job.
    asking: bool,
    /// The job reinstalls the system and keeps the files.
    keep: bool,
    /// The phase of the job (disk_abi.h, C3_ERASE_*), 0 before it starts.
    step: u8,
    /// When the job started and when its phase began (sys::now_ms()).
    started: u32,
    phase_at: u32,
    /// How long the phases before this one took, in ms.
    past: u32,
}

/// No partitions, or nothing at the start of a disk without a table.
fn empty(entry: &Entry) -> bool {
    entry.parts.iter().all(|p| p.number == 0 && p.blank)
}

/// The words of the list's state column.
fn state_of(entry: &Entry) -> &'static str {
    let has = |kinds: &[&str]| entry.parts.iter().any(|p| kinds.contains(&p.kind()));
    if entry.disk.system {
        "In use"
    } else if let Some(why) = entry.refused {
        why
    } else if entry.parts.iter().any(|p| p.windows) || has(&["Microsoft reserved", "Windows recovery"]) {
        "Windows"
    } else if has(&["Linux", "Linux swap"]) {
        "Linux"
    } else if empty(entry) {
        "Empty"
    } else {
        "Data"
    }
}

/// The disk as the parts of a bar, in the words and colours of Disks.
fn bar_of(entry: &Entry) -> Vec<(String, Color, u64)> {
    let mut parts: Vec<&Part> = entry.parts.iter().collect();
    parts.sort_by_key(|p| p.start);
    if empty(entry) {
        return alloc::vec![(String::from("Empty"), theme::bar_bg(), entry.disk.size.max(1))];
    }
    parts
        .iter()
        .map(|p| {
            let (word, color) = match p.kind() {
                "EFI system" => ("EFI", theme::text2()),
                "Microsoft reserved" => ("Reserved", theme::text2()),
                "Windows recovery" => ("Recovery", theme::text2()),
                _ if p.windows => ("Windows", theme::blue()),
                "Linux" | "Linux swap" => ("Linux", theme::blue()),
                _ if p.fs == "SenFS" => (NAME, theme::teal()),
                _ => ("Data", theme::yellow()),
            };
            (format!("{} {}", word, size::disk(p.size)), color, p.size)
        })
        .collect()
}

impl State {
    /// Read the disks again and choose the page that fits them. Nothing is selected.
    fn load(&mut self) {
        let mut list: Vec<Entry> = disks::list()
            .into_iter()
            .map(|disk| {
                let parts = disks::parts(disk.id).unwrap_or_default();
                let refused = if disk.system { Some("In use") } else { disks::install_refusal(&disk) };
                let words: Vec<&str> = disk.model.split_whitespace().collect();
                let mut name = if disk.system {
                    String::from("This USB stick")
                } else if words.is_empty() {
                    disk.name.clone()
                } else {
                    words.join(" ")
                };
                if !disk.serial_tail.is_empty() {
                    name = format!("{} {}", name, disk.serial_tail);
                }
                let least = disks::install_minimum(&disk);
                Entry { disk, parts, refused, name, least }
            })
            .collect();
        list.sort_by_key(|e| e.disk.system);
        self.page = if list.iter().all(|e| e.disk.system) {
            Page::NoDisk
        } else if list.iter().all(|e| e.refused.is_some()) {
            Page::NeedsDisk
        } else {
            Page::Choose
        };
        self.disks = list;
        self.selected = None;
    }

    fn chosen(&self) -> Option<&Entry> {
        self.selected.and_then(|i| self.disks.get(i))
    }
}

fn text(ui: &mut Ui, font: Font, x: i32, y: i32, words: &str, color: Color) {
    ui.canvas().text(font, x, y, words, color);
}

/// A line of text in the middle of the pane.
fn centred(ui: &mut Ui, font: Font, y: i32, words: &str, color: Color) {
    text(ui, font, CX + (CW - text_width(font, words)) / 2, y, words, color);
}

/// Text wrapped to the width of the pane's content, from `y`; the y under it.
fn para(ui: &mut Ui, y: i32, words: &str, color: Color) -> i32 {
    let mut y = y;
    for line in ui::wrap_text(Font::Body, words, IW) {
        text(ui, Font::Body, IX, y, &line, color);
        y += font_height(Font::Body) + 4;
    }
    y
}

/// The pink tile, `size` px wide and high, with its top left at (x, y) and the mark (`n` px) in its middle.
fn tile_at(ui: &mut Ui, x: i32, y: i32, size: i32, mask: &[u8], n: i32) {
    let (back, ink) = (theme::pink(), theme::on_accent());
    let s = ui.canvas();
    s.rrect(x, y, size, size, size / 5, back);
    let (x, y) = (x + (size - n) / 2, y + (size - n) / 2);
    for (i, &a) in mask.iter().enumerate() {
        if a == 0 {
            continue;
        }
        let mix = |shift: u32| {
            let (b, f) = ((back >> shift) & 0xff, (ink >> shift) & 0xff);
            ((b * (255 - u32::from(a)) + f * u32::from(a)) / 255) << shift
        };
        let color = 0xff00_0000 | mix(16) | mix(8) | mix(0);
        s.cell(x + i as i32 % n, y + i as i32 / n, 1, 1, color);
    }
}

/// The tile in the middle of the pane.
fn tile(ui: &mut Ui, y: i32, size: i32, mask: &[u8], n: i32) {
    tile_at(ui, CX + (CW - size) / 2, y, size, mask, n);
}

/// The column of steps: the ones done, the one shown (pink and bold) and the ones to come.
fn steps(ui: &mut Ui, at: usize, failed: bool) {
    let s = ui.canvas();
    s.fill(0, 0, STEPS_W, WINDOW_H, theme::bar_bg());
    s.fill(STEPS_W - theme::BORDER, 0, theme::BORDER, WINDOW_H, theme::line());
    tile_at(ui, (STEPS_W - 48) / 2, 22, 48, &logo::MARK_30, 30);
    let mut y = 96;
    for (i, name) in STEPS.iter().enumerate() {
        let cy = y + LINE_H / 2;
        let (dot, color, font) = if i == at {
            (if failed { theme::red() } else { theme::pink() }, theme::fg(), Font::Bold)
        } else if i < at {
            (theme::text2(), theme::text2(), Font::Body)
        } else {
            (theme::line(), theme::text2(), Font::Body)
        };
        let s = ui.canvas();
        if i < at {
            s.icon12("tick", 18, cy - 6, theme::teal()); // done
        } else {
            s.circle(24, cy, 5, dot);
            if i > at {
                s.circle(24, cy, 4, theme::bar_bg()); // a ring: not there yet
            }
        }
        s.text(font, 38, y + (LINE_H - font_height(font)) / 2, name, color);
        y += LINE_H + 4;
    }
}

/// The page's heading, and the pane under it.
fn page(ui: &mut Ui, heading: &str) {
    text(ui, Font::Bold, CX, HEAD_Y, heading, theme::fg());
    let s = ui.canvas();
    s.fill(CX, PANE_Y, CW, PANE_H, theme::line());
    s.fill(CX + theme::BORDER, PANE_Y + theme::BORDER, CW - 2 * theme::BORDER, PANE_H - 2 * theme::BORDER, theme::bg());
}

#[derive(Clone, Copy, PartialEq)]
enum Kind {
    Normal,
    Primary,
    Danger,
}

/// The row of buttons under the pane, at its right, 8 px apart.
fn footer(ui: &mut Ui, buttons: &[(&str, Kind, bool)]) -> Option<usize> {
    let widths: Vec<i32> = buttons.iter().map(|b| ui.button_width(b.0).max(88)).collect();
    let total: i32 = widths.iter().sum::<i32>() + SIDE * (buttons.len() as i32 - 1);
    let y = PANE_Y + PANE_H + (FOOT_H - theme::CTRL_H) / 2;
    let mut x = CX + CW - total;
    let mut pressed = None;
    // Enter never presses the button that erases
    let enter = matches!(ui.key_pressed(), Some(k) if k.code == key::ENTER);
    for (i, (label, kind, enabled)) in buttons.iter().enumerate() {
        ui.region(Rect { x, y, w: widths[i], h: theme::CTRL_H }, |ui| {
            let hit = match kind {
                Kind::Normal => ui.button_w(label, widths[i], false, *enabled),
                Kind::Primary => ui.button_w(label, widths[i], true, *enabled),
                Kind::Danger => ui.danger_button_enabled(label, *enabled) && !enter,
            };
            if hit {
                pressed = Some(i);
            }
        });
        x += widths[i] + SIDE;
    }
    pressed
}

/// Words at the left of the button row.
fn footnote(ui: &mut Ui, words: &str) {
    let y = PANE_Y + PANE_H + (FOOT_H - font_height(Font::Small)) / 2;
    text(ui, Font::Small, CX, y, words, theme::text2());
}

/// Enter, when no button has the keyboard: what Continue does.
fn enter(ui: &Ui) -> bool {
    !ui.has_focus() && matches!(ui.key_pressed(), Some(k) if k.code == key::ENTER)
}

/// Esc: what Go Back does.
fn escape(ui: &Ui) -> bool {
    matches!(ui.key_pressed(), Some(k) if k.code == key::ESC)
}

/// The list of disks at `y`, as high as its rows. With `select`, a disk that can be written is chosen with the
/// mouse or the arrow keys.
fn list(ui: &mut Ui, state: &mut State, y: i32, select: bool) -> i32 {
    let shown = (state.disks.len() as i32).clamp(1, LIST_ROWS);
    let r = Rect { x: IX, y, w: IW, h: shown * LINE_H + 2 * theme::BORDER + 4 };
    ui.canvas().fill(r.x, r.y, r.w, r.h, theme::line());
    ui.canvas().fill(r.x + theme::BORDER, r.y + theme::BORDER, r.w - 2 * theme::BORDER, r.h - 2 * theme::BORDER, theme::bg());
    let mut moved = false;
    if select {
        let step = match ui.key_pressed() {
            Some(k) if k.code == key::DOWN => 1,
            Some(k) if k.code == key::UP => -1,
            _ => 0,
        };
        if step != 0 {
            let n = state.disks.len() as i32;
            let mut at = state.selected.map_or(if step > 0 { -1 } else { n }, |i| i as i32);
            loop {
                at += step;
                if at < 0 || at >= n {
                    break;
                }
                if state.disks[at as usize].refused.is_none() {
                    state.selected = Some(at as usize);
                    moved = true;
                    ui.request_frame();
                    break;
                }
            }
        }
    }
    let area = Rect { x: r.x + 3, y: r.y + theme::BORDER + 2, w: r.w - 6, h: shown * LINE_H };
    let content = state.disks.len() as i32 * LINE_H;
    ui.region(area, |ui| {
        ui.scroll_view(area.h, content, LINE_H, |ui, view| {
            if let Some(at) = state.selected.filter(|_| moved) {
                let top = at as i32 * LINE_H;
                view.offset = view.offset.clamp(top + LINE_H - view.rect.h, top);
            }
            for i in 0..state.disks.len() {
                let line = Rect { x: view.rect.x, y: view.screen_y(i as i32 * LINE_H), w: view.rect.w, h: LINE_H };
                let free = state.disks[i].refused.is_none();
                if select && free && ui.area(line).clicked {
                    state.selected = Some(i);
                    ui.request_frame();
                }
                let chosen = select && state.selected == Some(i);
                if chosen {
                    ui.canvas().fill(line.x, line.y, line.w, line.h, theme::pink());
                }
                let color = if chosen { theme::on_accent() } else if free { theme::fg() } else { theme::text2() };
                let e = &state.disks[i];
                let ty = line.y + (LINE_H - font_height(Font::Body)) / 2;
                let (name, bytes, word) = (e.name.clone(), size::disk(e.disk.size), state_of(e));
                ui.canvas().icon12(if e.disk.system { "eject" } else { "box" }, line.x + SIDE, line.y + (LINE_H - 12) / 2, color);
                let nx = line.x + SIDE + 12 + ICON_GAP;
                text(ui, Font::Body, nx, ty, &ui::fit_text(Font::Body, &name, SIZE_X - nx + line.x - SIDE), color);
                text(ui, Font::Body, line.x + SIZE_X, ty, &bytes, color);
                text(ui, Font::Body, line.x + STATE_X, ty, &ui::fit_text(Font::Body, word, line.w - STATE_X - SIDE), color);
            }
        });
    });
    r.y + r.h
}

fn bar(ui: &mut Ui, y: i32, parts: &[(String, Color, u64)]) {
    let parts: Vec<(&str, Color, u64)> = parts.iter().map(|p| (p.0.as_str(), p.1, p.2)).collect();
    ui.disk_bar(Rect { x: IX, y, w: IW, h: BAR_H }, &parts);
}

fn welcome(ui: &mut Ui, state: &mut State) {
    page(ui, &format!("Welcome to the {} Installer", NAME));
    tile(ui, PANE_Y + 24, 64, &logo::MARK_40, 40);
    centred(ui, Font::Bold, PANE_Y + 100, &format!("{} {}", NAME, version()).trim_end(), theme::fg());
    let mut y = PANE_Y + 132;
    y = para(ui, y, &format!("You will be guided through the steps to install {} on this computer.", NAME), theme::fg()) + SPACE;
    y = para(ui, y, &format!("{} needs a disk of its own. Everything on the disk you choose is erased: keep a copy of what you need first.", NAME), theme::text2()) + SPACE;
    para(ui, y, "Nothing is written until you confirm.", theme::text2());
    footnote(ui, "A hobby system. No warranty.");
    match footer(ui, &[("Go Back", Kind::Normal, false), ("Continue", Kind::Primary, true)]) {
        Some(1) => state.page = Page::License,
        None if enter(ui) => state.page = Page::License,
        _ => return,
    }
    ui.request_frame();
}

/// The licence, in words a person reads; the full text is the GNU AGPL version 3.
const LICENSE: [&str; 7] = [
    "MeoOS is free software: you can redistribute it and modify it under the terms of the GNU Affero General Public License as published by the Free Software Foundation, version 3 of the License or (at your option) any later version.",
    "MeoOS is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License for more details.",
    "If you run a modified version of MeoOS that people use over a network, you must offer them its source code.",
    "SenFS is under the GNU Lesser General Public License, version 2.1 or later. Code from other projects keeps its own notices, which come with the source code.",
    "MeoOS is a hobby system. Installing it erases the disk you choose. Nobody is liable for data lost on it or for any other damage.",
    "The full text of the license: https://www.gnu.org/licenses/agpl-3.0.html",
    "Click Agree to accept these terms and continue.",
];

fn license(ui: &mut Ui, state: &mut State) {
    page(ui, "Software License Agreement");
    let area = Rect { x: CX + theme::BORDER + IN / 2, y: PANE_Y + theme::BORDER + 8, w: CW - 2 * theme::BORDER - IN, h: PANE_H - 2 * theme::BORDER - 16 };
    let lh = font_height(Font::Body) + 4;
    let mut lines: Vec<(String, bool)> = alloc::vec![(format!("{} SOFTWARE LICENSE", NAME.to_uppercase()), true), (String::new(), false)];
    for p in LICENSE {
        lines.extend(ui::wrap_text(Font::Body, p, area.w - 24).into_iter().map(|l| (l, false)));
        lines.push((String::new(), false));
    }
    let step = match ui.key_pressed() {
        Some(k) if k.code == key::DOWN => lh,
        Some(k) if k.code == key::UP => -lh,
        _ => 0,
    };
    let content = lines.len() as i32 * lh;
    ui.region(area, |ui| {
        ui.scroll_view(area.h, content, lh, |ui, view| {
            if step != 0 {
                view.offset = (view.offset + step).clamp(0, (content - view.rect.h).max(0));
                ui.request_frame();
            }
            for (i, (line, bold)) in lines.iter().enumerate() {
                let font = if *bold { Font::Bold } else { Font::Body };
                text(ui, font, view.rect.x + 8, view.screen_y(i as i32 * lh), line, theme::fg());
            }
        });
    });
    footnote(ui, "GNU AGPL, version 3 or later");
    match footer(ui, &[("Go Back", Kind::Normal, true), ("Agree", Kind::Primary, true)]) {
        Some(0) => state.page = Page::Welcome,
        None if escape(ui) => state.page = Page::Welcome,
        Some(1) => state.load(),
        None if enter(ui) => state.load(),
        _ => return,
    }
    ui.request_frame();
}

fn choose(ui: &mut Ui, state: &mut State) {
    page(ui, "Select a Disk");
    let y = para(ui, PANE_Y + IN, &format!("Select the disk where you want to install {}.", NAME), theme::fg()) + 4;
    let below = list(ui, state, y, true);
    if let Some(e) = state.chosen() {
        let (parts, least) = (bar_of(e), e.least);
        let model = if e.disk.model.trim().is_empty() { e.disk.name.clone() } else { String::from(e.disk.model.trim()) };
        let about = format!("{}, {}. Now: {}.", model, size::disk(e.disk.size), state_of(e));
        bar(ui, below + SPACE, &parts);
        let y = below + SPACE + BAR_H + SPACE;
        text(ui, Font::Body, IX, y, &ui::fit_text(Font::Body, &about, IW), theme::fg());
        let words = format!("Everything on this disk is erased. {} needs {} or more.", NAME, size::disk(least));
        para(ui, y + NOTE_H + 4, &words, theme::text2());
    } else {
        text(ui, Font::Body, IX, below + SPACE, "Disks in use or too small are dimmed.", theme::text2());
    }
    let can = state.chosen().is_some_and(|e| e.refused.is_none());
    match footer(ui, &[("Go Back", Kind::Normal, true), ("Continue", Kind::Primary, can)]) {
        Some(0) => state.page = Page::License,
        None if escape(ui) => state.page = Page::License,
        Some(1) => confirm_page(state),
        None if can && enter(ui) => confirm_page(state),
        _ => return,
    }
    ui.request_frame();
}

/// From the choice to the confirmation of the chosen disk.
fn confirm_page(state: &mut State) {
    state.report = state.chosen().and_then(|e| disks::install_report(&e.disk));
    state.drawn = false;
    state.page = Page::Confirm;
}

/// The two pages without a disk to choose: Go Back, Try again.
fn try_again(ui: &mut Ui, state: &mut State) {
    match footer(ui, &[("Go Back", Kind::Normal, true), ("Try Again", Kind::Primary, true)]) {
        Some(0) => state.page = Page::License,
        None if escape(ui) => state.page = Page::License,
        Some(1) => state.load(),
        _ => return,
    }
    ui.request_frame();
}

fn needs_disk(ui: &mut Ui, state: &mut State) {
    page(ui, "Select a Disk");
    let y = para(ui, PANE_Y + IN, &format!("{} needs a disk of its own. None of these can be used.", NAME), theme::fg()) + 4;
    let below = list(ui, state, y, false);
    if let Some(parts) = state.disks.iter().find(|e| !e.disk.system).map(bar_of) {
        bar(ui, below + SPACE, &parts);
        let least = state.disks.iter().map(|e| e.least).max().unwrap_or(0);
        let words = format!("Add a disk of {} or more inside the computer, then click Try Again.", size::disk(least));
        para(ui, below + SPACE + BAR_H + SPACE, &words, theme::text2());
    }
    try_again(ui, state);
}

fn no_disk(ui: &mut Ui, state: &mut State) {
    page(ui, "Select a Disk");
    centred(ui, Font::Bold, PANE_Y + 100, "No disk found", theme::fg());
    centred(ui, Font::Body, PANE_Y + 128, "The computer shows no disk besides this USB stick.", theme::text2());
    centred(ui, Font::Body, PANE_Y + 150, "Set the storage mode to AHCI in the firmware setup.", theme::text2());
    try_again(ui, state);
}

/// What is on the disk, in a box of rows that scrolls by the wheel and the arrow keys.
fn found(ui: &mut Ui, y: i32, rows: &[disks::Row], fresh: bool) {
    let frame = Rect { x: IX, y, w: IW, h: BOX_ROWS * ROW_H + GAP };
    ui.canvas().fill(frame.x, frame.y, frame.w, frame.h, theme::line());
    ui.canvas().fill(frame.x + theme::BORDER, frame.y + theme::BORDER, frame.w - 2 * theme::BORDER, frame.h - 2 * theme::BORDER, theme::bg());
    let step = match ui.key_pressed() {
        Some(k) if k.code == key::DOWN => ROW_H,
        Some(k) if k.code == key::UP => -ROW_H,
        _ => 0,
    };
    let inner = GAP / 2;
    let area = Rect { x: frame.x + inner, y: frame.y + inner, w: frame.w - 2 * inner, h: BOX_ROWS * ROW_H };
    let content = rows.len() as i32 * ROW_H;
    ui.region(area, |ui| {
        ui.scroll_view(area.h, content, ROW_H, |ui, view| {
            if fresh {
                view.offset = 0; // another disk starts at its top
            }
            if step != 0 {
                view.offset = (view.offset + step).clamp(0, (content - view.rect.h).max(0));
                ui.request_frame();
            }
            for (i, row) in rows.iter().enumerate() {
                let y = view.screen_y(i as i32 * ROW_H);
                let icon = match row.kind {
                    disks::RowKind::System => "gear",
                    disks::RowKind::Volume => "box",
                    disks::RowKind::Encrypted => "lock",
                    disks::RowKind::Unknown => "warn",
                };
                let (x, right) = (view.rect.x + SIDE, view.rect.x + view.rect.w - SIDE);
                let ty = y + (ROW_H - font_height(Font::Body)) / 2;
                let size_x = right - text_width(Font::Body, &row.size);
                ui.canvas().icon12(icon, x, y + (ROW_H - 12) / 2, theme::text2());
                let name_x = x + 12 + ICON_GAP;
                text(ui, Font::Body, name_x, ty, &ui::fit_text(Font::Body, &row.label, size_x - name_x - GAP), theme::fg());
                text(ui, Font::Body, size_x, ty, &row.size, theme::text2());
            }
        });
    });
}

fn confirm(ui: &mut Ui, state: &mut State) {
    let Some(entry) = state.chosen() else {
        state.page = Page::Choose;
        return;
    };
    let (disk, name) = (entry.disk.clone(), entry.name.clone());
    let keep = state.report.as_ref().is_some_and(|r| r.keep);
    page(ui, if keep { "Install or Erase" } else { "Erase and Install" });
    let title = if keep { format!("Install {} on {}?", NAME, name) } else { format!("Erase \u{201c}{}\u{201d} and install {}?", name, NAME) };
    let mut y = PANE_Y + IN;
    text(ui, Font::Bold, IX, y, &ui::fit_text(Font::Bold, &title, IW), theme::fg());
    y += font_height(Font::Bold) + SPACE;
    let (rows, warnings) = state.report.as_ref().map(|r| (r.rows.clone(), r.warnings.clone())).unwrap_or_default();
    // what follows, when there is something to say, then that there is no way back
    let mut notes: Vec<&str> = warnings.iter().map(String::as_str).collect();
    if state.report.is_none() {
        notes.push("The disk cannot be looked at any more.");
    }
    if keep {
        notes.truncate(1);
        notes.push("Keep My Files replaces only the system.");
        notes.push("Erasing cannot be undone.");
    } else {
        notes.push("This cannot be undone.");
    }
    let fresh = !core::mem::replace(&mut state.drawn, true); // the page's first frame
    let about = format!("{}, {}", if disk.model.trim().is_empty() { disk.name.as_str() } else { disk.model.trim() }, size::disk(disk.size));
    text(ui, Font::Body, IX, y, &ui::fit_text(Font::Body, &about, IW), theme::text2());
    y += NOTE_H + SPACE;
    if rows.is_empty() {
        y = para(ui, y, "Nothing was found on this disk.", theme::fg()) + SPACE;
    } else {
        text(ui, Font::Body, IX, y, "What is on the disk now:", theme::fg());
        y += NOTE_H + 2;
        found(ui, y, &rows, fresh);
        y += BOX_ROWS * ROW_H + GAP + SPACE;
    }
    y = para(ui, y, &format!("{} makes two volumes on it: a small one the computer starts from, and one for the system's settings and your files.", NAME), theme::text2()) + SPACE;
    for words in notes {
        let ty = y + (NOTE_H - font_height(Font::Body)) / 2;
        text(ui, Font::Body, IX, ty, &ui::fit_text(Font::Body, words, IW), theme::text_red());
        y += NOTE_H;
    }
    // Enter and Esc go back, and never press the button that erases. Not in the first frame: the Enter that
    // opened the page may still be there.
    let back = !fresh && !ui.has_focus() && (enter(ui) || escape(ui));
    let ready = state.report.is_some();
    let mut buttons = alloc::vec![("Go Back", Kind::Normal, true), ("Erase and Install", Kind::Danger, ready)];
    if keep {
        buttons.insert(1, ("Keep My Files", Kind::Normal, ready));
    }
    let pressed = footer(ui, &buttons);
    match pressed {
        Some(0) => state.page = Page::Choose,
        None if back => state.page = Page::Choose,
        Some(i) => {
            let keep_files = keep && i == 1;
            let target = if keep_files { disks::reinstall_target(&disk) } else { disks::erase_target(&disk) };
            match sys::admin_request("disk-install", &target) {
                AdminAnswer::Granted => {
                    state.asking = true;
                    state.keep = keep_files;
                    state.step = 0;
                    state.page = Page::Progress;
                }
                AdminAnswer::Cancelled | AdminAnswer::Refused => {}
            }
        }
        _ => return,
    }
    ui.request_frame();
}

/// The phases of the job (disk_abi.h, C3_ERASE_*): what the page says, and about how long each takes on a PC,
/// in ms. The bar and the time left follow these and the clock.
const PHASES: [(&str, u32); 4] = [
    ("Preparing the disk", 3_000),
    ("Writing the partition table", 2_000),
    ("Copying the system and making the data volume", 25_000),
    ("Checking the copy", 8_000),
];

/// How far the job is, in per mille, and the ms it still needs, from its phase and the time in it.
fn estimate(state: &State, now: u32) -> (i32, u32) {
    let total: u32 = PHASES.iter().map(|p| p.1).sum();
    let at = usize::from(state.step.clamp(1, 4)) - 1;
    let before: u32 = PHASES[..at].iter().map(|p| p.1).sum();
    let (expect, spent) = (PHASES[at].1, now.wrapping_sub(state.phase_at));
    // a phase that runs long stops short of its end, and its time left is never shown as nothing
    let inside = spent.min(expect * 95 / 100);
    let left = total - before - inside;
    let left = if spent > expect { left.max(5_000) } else { left };
    (((before + inside) as u64 * 1000 / u64::from(total)) as i32, left)
}

fn time_left(ms: u32) -> String {
    let s = ms / 1000;
    if s < 10 {
        String::from("Less than 10 seconds remaining")
    } else if s < 60 {
        format!("About {} seconds remaining", (s + 9) / 10 * 10)
    } else if s < 90 {
        String::from("About a minute remaining")
    } else {
        format!("About {} minutes remaining", (s + 30) / 60)
    }
}

fn progress(ui: &mut Ui, state: &mut State) {
    page(ui, &format!("Installing {}", NAME));
    tile(ui, PANE_Y + 40, 64, &logo::MARK_40, 40);
    let name = state.chosen().map(|e| e.name.clone()).unwrap_or_default();
    centred(ui, Font::Bold, PANE_Y + 124, &ui::fit_text(Font::Bold, &format!("Installing {} on \u{201c}{}\u{201d}", NAME, name), IW), theme::fg());
    let now = sys::now_ms();
    let (done, left) = if state.step == 0 { (0, 0) } else { estimate(state, now) };
    let (w, x, y) = (IW - 40, IX + 20, PANE_Y + 160);
    let s = ui.canvas();
    s.rrect(x, y, w, 8, 4, theme::bar_bg());
    if done > 0 {
        s.rrect(x, y, (w * done / 1000).max(8), 8, 4, theme::pink());
    }
    let phase = if state.step == 0 { "Starting" } else { PHASES[usize::from(state.step.clamp(1, 4)) - 1].0 };
    centred(ui, Font::Body, y + 20, phase, theme::fg());
    if state.step > 0 {
        centred(ui, Font::Body, y + 42, &time_left(left), theme::text2());
    }
    centred(ui, Font::Small, PANE_Y + PANE_H - 32, "Keep the USB stick in and the computer on.", theme::text2());
    if state.asking {
        // one frame shows the page before the job starts
        state.asking = false;
        ui.request_frame_in(100);
        return;
    }
    if state.step == 0 {
        let start = if state.keep { disks::reinstall } else { disks::install };
        let started = state.chosen().map_or(Err(-19), |e| start(&e.disk));
        if let Err(e) = started {
            state.error = e;
            state.written = false;
            state.page = Page::NotInstalled;
            ui.request_frame();
            return;
        }
        state.step = 1;
        state.started = now;
        state.phase_at = now;
        state.past = 0;
    }
    match disks::job() {
        Some(j) if j.running => {
            let phase = j.phase.clamp(1, 4);
            if phase != state.step {
                state.past = now.wrapping_sub(state.started);
                state.phase_at = now;
                state.step = phase;
            }
            ui.request_frame_in(250);
        }
        job => {
            state.error = job.map_or(0, |j| j.error);
            state.written = job.is_none_or(|j| j.wrote);
            state.page = match job {
                Some(j) if j.error == 0 => Page::Done,
                _ => Page::NotInstalled,
            };
            ui.request_frame();
        }
    }
}

fn done(ui: &mut Ui, state: &State) {
    page(ui, "Summary");
    tile(ui, PANE_Y + 40, 64, &logo::MARK_40, 40);
    centred(ui, Font::Bold, PANE_Y + 124, "The installation was completed successfully.", theme::fg());
    let mut y = PANE_Y + 156;
    for words in [
        format!("{} is installed on \u{201c}{}\u{201d}.", NAME, state.chosen().map(|e| e.name.as_str()).unwrap_or("the disk")),
        String::from("Remove the USB stick, then click Restart."),
        String::from("If the computer starts from the stick again, choose the disk in its boot menu."),
    ] {
        for line in ui::wrap_text(Font::Body, &words, IW) {
            centred(ui, Font::Body, y, &line, theme::text2());
            y += NOTE_H + 2;
        }
        y += 4;
    }
    match footer(ui, &[("Later", Kind::Normal, true), ("Restart", Kind::Primary, true)]) {
        Some(0) => ui.close(),
        Some(1) => disks::restart_after_install(),
        None if enter(ui) => disks::restart_after_install(),
        _ => {}
    }
}

fn why(error: i32) -> &'static str {
    match error {
        -1 => "The disk can't be written.",
        -2 => "This system carries no image to install.",
        -5 => "The disk could not be written or read back.",
        -12 => "There is not enough memory.",
        -13 => "Not approved.",
        -16 => "Another disk is being written.",
        -19 => "The disk is gone.",
        -74 => "The copy on the disk is not the same as this system.",
        -116 => "The disk is not the one that was confirmed.",
        _ => "",
    }
}

fn not_installed(ui: &mut Ui, state: &mut State) {
    page(ui, "Summary");
    tile(ui, PANE_Y + 40, 64, &logo::MARK_40, 40);
    centred(ui, Font::Bold, PANE_Y + 124, &format!("{} was not installed", NAME), theme::fg());
    if state.written {
        centred(ui, Font::Body, PANE_Y + 156, "The disk was changed and can't be used yet.", theme::text_red());
    } else {
        centred(ui, Font::Body, PANE_Y + 156, "Nothing was written.", theme::text2());
    }
    centred(ui, Font::Body, PANE_Y + 180, why(state.error), theme::text2());
    match footer(ui, &[("Quit", Kind::Normal, true), ("Try Again", Kind::Primary, true)]) {
        Some(0) => ui.close(),
        Some(1) => {
            state.load();
            ui.request_frame();
        }
        _ => {}
    }
}

fn run(_args: Vec<String>) {
    let mut state = State {
        page: Page::Welcome,
        shown: Page::Welcome,
        disks: Vec::new(),
        selected: None,
        report: None,
        error: 0,
        drawn: false,
        written: false,
        asking: false,
        keep: false,
        step: 0,
        started: 0,
        phase_at: 0,
        past: 0,
    };
    ui::run_fixed(&format!("Install {}", NAME), WINDOW_W, WINDOW_H, |ui| {
        ui.edge_to_edge();
        if state.shown != state.page {
            state.shown = state.page;
            ui.blur(); // no ring until Tab, and the arrow keys and Enter are the page's
        }
        steps(ui, state.page.step(), state.page == Page::NotInstalled);
        match state.page {
            Page::Welcome => welcome(ui, &mut state),
            Page::License => license(ui, &mut state),
            Page::Choose => choose(ui, &mut state),
            Page::NeedsDisk => needs_disk(ui, &mut state),
            Page::NoDisk => no_disk(ui, &mut state),
            Page::Confirm => confirm(ui, &mut state),
            Page::Progress => progress(ui, &mut state),
            Page::Done => done(ui, &state),
            Page::NotInstalled => not_installed(ui, &mut state),
        }
    });
}

meokit::app!(run);
