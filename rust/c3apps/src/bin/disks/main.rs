//! Disks: the drives of the machine, their partitions, and what uses the space of the system volume; mount and
//! eject volumes and erase disks: external ones, and internal ones where the build allows (docs/system/disks-design.md). Every rule is enforced by the kernel; the app
//! only greys out what would be refused and says why, in the status bar. A disk is never refused for what it holds:
//! the dialog and the question at the machine say what will be lost.
#![no_std]
#![no_main]
extern crate alloc;

mod usage;
mod volumes;
mod words;

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::cell::RefCell;
use meokit::disks::{self, Check, CheckState, Disk, Job, Lock, Part, Warning};
use meokit::fs;
use meokit::gfx::{font_height, Font};
use meokit::sys::{self, AdminAnswer};
use meokit::ui::{self, theme, Rect, Ui, FILL};
use usage::Usage;
use volumes::Row;

/// The column of disks, its line included.
const LEFT_W: i32 = 161;
const WINDOW_W: i32 = 720;
const WINDOW_H: i32 = 432;
/// A line of text in a dialog.
const MESSAGE_H: i32 = 20;
/// The name a new volume gets unless the user types another one (external disks only).
const NEW_LABEL: &str = "Untitled";

struct State {
    disks: Vec<Disk>,
    selected: Option<usize>,
    /// The partitions of the selected disk, or why they cannot be shown.
    parts: Result<Vec<Part>, ()>,
    /// The selected row of the volume table.
    part_row: Option<usize>,
    usage: Usage,
    usage_row: Option<usize>,
    /// Total and used bytes of the system volume.
    volume: Option<(u64, u64)>,
    /// The erase question is open.
    erasing: bool,
    /// What its Name field holds.
    name: String,
    tab: usize,
    /// What the last action said.
    notice: String,
    /// The erase that runs.
    job: Option<Job>,
    /// The running or last check of a volume.
    check: Option<Check>,
}

impl State {
    fn load(selected: Option<u32>) -> State {
        let disks = disks::list();
        let at = disks.iter().position(|d| Some(d.id) == selected).or_else(|| disks.iter().position(|d| d.system));
        let mut state = State {
            selected: at.or(if disks.is_empty() { None } else { Some(0) }),
            disks,
            parts: Ok(Vec::new()),
            part_row: None,
            usage: Usage::start(),
            usage_row: None,
            volume: fs::disk_usage(),
            erasing: false,
            name: String::new(),
            tab: 0,
            notice: String::new(),
            job: disks::job().filter(|j| j.running),
            check: disks::check_state().filter(|c| c.state == CheckState::Running),
        };
        state.load_parts();
        state
    }

    fn disk(&self) -> Option<&Disk> {
        self.selected.and_then(|i| self.disks.get(i))
    }

    fn load_parts(&mut self) {
        self.parts = match self.disk() {
            Some(disk) => disks::parts(disk.id).ok_or(()),
            None => Ok(Vec::new()),
        };
        let rows = self.rows();
        self.part_row = self.disk().and_then(|d| volumes::first_choice(d, rows.as_deref().unwrap_or(&[])));
    }

    /// The rows of the volume table; `None` when the partitions cannot be read.
    fn rows(&self) -> Option<Vec<Row>> {
        let disk = self.disk()?;
        self.parts.as_deref().ok().map(|parts| volumes::rows(disk, parts))
    }
}

/// The column of disks, grouped.
fn column(ui: &mut Ui, state: &mut State) {
    let names = words::short_names(&state.disks);
    let mut entries: Vec<(&str, meokit::gfx::Color, &str)> = Vec::new();
    let mut disks_of: Vec<Option<usize>> = Vec::new();
    for (heading, external) in [("#Internal", false), ("#External", true)] {
        let mut group: Vec<usize> = (0..state.disks.len()).filter(|&i| state.disks[i].external == external).collect();
        group.sort_by_key(|&i| !state.disks[i].system);
        if group.is_empty() {
            continue;
        }
        entries.push((heading, theme::bg(), ""));
        disks_of.push(None);
        for i in group {
            let (color, glyph) = words::tile(&state.disks[i]);
            entries.push((&names[i], color, glyph));
            disks_of.push(Some(i));
        }
    }
    let mut at = disks_of.iter().position(|d| *d == state.selected).unwrap_or(0);
    let (w, h) = (ui.width_available(), ui.height_available());
    let top = ui.place(0, 0);
    let list = Rect { x: top.x, y: top.y, w, h };
    ui.region(list, |ui| {
        if ui.sidebar_glyphs(&entries, &mut at) {
            if let Some(i) = disks_of.get(at).copied().flatten() {
                state.selected = Some(i);
                state.notice.clear();
                state.load_parts();
            }
        }
    });
    ui.spacer(list.h);
}

/// Why the selected disk cannot be erased; empty when it can.
fn locked_because(disk: &Disk) -> &'static str {
    match disk.lock {
        Lock::None => "",
        Lock::System => "System disk: layout locked",
        Lock::Internal => "Internal disk: this system cannot erase it",
        Lock::Unreadable => "This disk cannot be read: locked",
        Lock::ReadOnly => "This disk takes no writes: locked",
        Lock::Machine => "USB not supported yet: this computer cannot write it",
        Lock::NoSystem => "Which disk the system runs from is not certain: locked",
        Lock::Twin => "It has the identifier of the system disk: locked",
    }
}

fn failure(error: i32) -> &'static str {
    match error {
        -1 => "The disk is locked or a volume of it is mounted",
        -13 => "Not approved",
        -16 => "It is in use",
        -19 => "The disk is gone",
        -22 => "There is no SenFS or FAT32 volume there, or the name cannot be used",
        -116 => "The disk changed; look again",
        _ => "It failed",
    }
}

/// Reads the disks again and keeps what the user was doing.
fn reload(state: &mut State) {
    let (notice, job, check, tab) = (core::mem::take(&mut state.notice), state.job, state.check.take(), state.tab);
    *state = State::load(state.disk().map(|d| d.id));
    state.notice = notice;
    state.job = job;
    state.check = check;
    state.tab = tab;
}

/// The volume that Check looks at: the mounted volume of the selected partition, or the system volume.
fn checkable(disk: &Disk, part: Option<&Part>) -> Option<String> {
    if disk.system {
        Some(String::from("/"))
    } else {
        part.filter(|p| p.fs != "FAT").and_then(|p| p.mounted.clone())   // a FAT volume has nothing to check
    }
}

/// The selected partition.
fn selected_part(state: &State) -> Option<Part> {
    match state.part_row.and_then(|i| state.rows()?.into_iter().nth(i))? {
        Row::Part(p) => Some(p),
        Row::Free(_) => None,
    }
}

/// The toolbar's buttons for the volumes: check, mount or eject for the selected partition, erase for the disk.
/// Check and mount or eject are there only where they can apply.
fn actions(ui: &mut Ui, state: &mut State) {
    let Some(disk) = state.disk().cloned() else { return };
    let part = selected_part(state);
    let mounted = state.parts.as_ref().is_ok_and(|p| p.iter().any(|p| p.mounted.is_some()));
    let busy = state.job.is_some();
    let target = checkable(&disk, part.as_ref());
    let checking = state.check.as_ref().is_some_and(|c| c.state == CheckState::Running);
    let check = if checking { Some("Stop check") } else { target.is_some().then_some("Check") };
    let attach = part.as_ref().filter(|_| !disk.system).map(|p| if p.mounted.is_some() { "Eject" } else { "Mount" });
    const ERASE: &str = "Erase...";
    let labels = [check, attach, Some(ERASE)];
    let width: i32 = labels.iter().flatten().map(|l| ui.button_width(l) + theme::ROW_GAP).sum::<i32>() - theme::ROW_GAP;
    ui.push_right(width);

    if let Some(label) = check {
        if ui.button_enabled(label, checking || !busy) {
            if checking {
                disks::check_cancel();
            } else if let Some(at) = &target {
                match disks::check(at) {
                    Ok(()) => {
                        state.check = disks::check_state();
                        state.notice.clear();
                    }
                    Err(e) => state.notice = String::from(failure(e)),
                }
            }
        }
    }
    let mut done = None;
    if let (Some(label), Some(p)) = (attach, &part) {
        let can = !busy && (p.mounted.is_some() || p.mountable);
        if ui.button_enabled(label, can) {
            done = Some(if p.mounted.is_some() { disks::unmount(disk.id, p.number) } else { disks::mount(disk.id, p.number) });
        }
    }
    // red only while it can be pressed: the design greys it like any other button
    let can_erase = disk.lock == Lock::None && !mounted && !busy;
    let erase = if can_erase { ui.danger_button(ERASE) } else { ui.button_enabled(ERASE, false) };
    if erase {
        state.erasing = true;
        state.name = String::from(NEW_LABEL);
        state.notice.clear();
    }
    if let Some(result) = done {
        state.notice = result.err().map_or_else(String::new, |e| String::from(failure(e)));
        reload(state);
    }
}

/// The strip under the title bar: which view, and what can be done in it.
fn toolbar(ui: &mut Ui, state: &mut State) {
    ui.toolbar(|ui| {
        ui.segmented(&["Volumes", "Usage"], &mut state.tab);
        if state.tab == 0 {
            actions(ui, state);
        } else if state.disk().is_some_and(|d| d.system) {
            const SHOW: &str = "Show in Files";
            ui.push_right(ui.button_width(SHOW));
            if ui.button(SHOW) && sys::launch_args("explorer", &[&state.usage.folder(state.usage_row)]).is_err() {
                state.notice = String::from("Files could not be opened");
            }
        }
    });
}

/// What the confirmation says will be deleted: the system on the disk, else what was found on it.
fn warning(disk: &Disk, parts: &[Part]) -> String {
    let has = |kinds: &[&str], fs: &[&str]| parts.iter().any(|p| kinds.contains(&p.kind()) || fs.contains(&p.fs));
    let found = match disk.warning {
        Warning::Unreadable => return String::from("Parts of this disk cannot be read. All of it will be deleted."),
        Warning::NotUnderstood => return String::from("This disk is not understood. All of it will be deleted."),
        Warning::System if parts.iter().any(|p| p.windows) || has(&["Microsoft reserved", "Windows recovery"], &[]) => "Windows",
        Warning::System if has(&["Linux", "Linux swap"], &["ext", "LUKS", "XFS", "btrfs", "RAID member"]) => "Linux",
        Warning::System => "Another system",
        Warning::None => parts.iter().map(|p| p.fs).find(|fs| !fs.is_empty()).unwrap_or("Everything"),
    };
    format!("{} on this disk will be deleted.", found)
}

/// The question about an external disk, with the name of the new volume. The button pressed, if one was.
fn ask_external(ui: &mut Ui, title: &str, message: &str, name: &mut String) -> Option<usize> {
    // the message takes two lines when its two sentences do not fit in one
    let (first, second) = match message.split_once(". ") {
        Some((a, b)) => (format!("{}.", a), b),
        None => (String::from(message), ""),
    };
    let lines = if second.is_empty() { 1 } else { 2 };
    let height = 2 * (theme::ROW_H + theme::SP2) + lines * MESSAGE_H;
    let valid = disks::name_ok(name);
    let answer = ui.form_window("Disks", title, theme::FORM_W, height, &["Cancel", "Erase"], true, |ui| {
        ui.label_row("Name", |ui| {
            ui.text_input(name);
        });
        // one format only: shown, not chosen
        ui.label_row("Format", |ui| {
            let r = ui.place(theme::FIELD_W, theme::CTRL_H);
            let s = ui.canvas();
            s.border(r.x, r.y, r.w, r.h, theme::RADIUS, theme::BORDER, theme::line());
            s.text(Font::Body, r.x + theme::CELL_PAD, r.y + (r.h - font_height(Font::Body)) / 2, "SenFS", theme::text2());
        });
        for line in [first.as_str(), second].into_iter().filter(|l| !l.is_empty()) {
            let w = ui.width_available();
            let r = ui.place(w, MESSAGE_H);
            ui.canvas().text(Font::Body, r.x, r.y, line, theme::text_red());
        }
        if !valid {
            ui.form_error("This name cannot be used");
        }
    });
    // Erase does nothing while the name cannot be used
    answer.filter(|&a| a != 1 || disks::name_ok(name))
}

/// The question, the administrator's dialog, and the start of the job. Call last in the frame.
fn confirm_erase(ui: &mut Ui, state: &mut State) {
    if !state.erasing {
        return;
    }
    let Some(disk) = state.disk().cloned() else { return };
    let title = format!("Erase {}?", words::heading(&disk, &disk.name));
    let message = warning(&disk, state.parts.as_deref().unwrap_or(&[]));
    let answer = if disk.external {
        ask_external(ui, &title, &message, &mut state.name)
    } else {
        ui.dialog_danger(&title, &message, &["Cancel", "Erase"])
    };
    let Some(answer) = answer else { return };
    state.erasing = false;
    if answer != 1 {
        return;
    }
    let label = if disk.external { state.name.as_str() } else { NEW_LABEL };
    state.notice = match sys::admin_request(disks::erase_action(&disk), &disks::erase_target(&disk)) {
        AdminAnswer::Granted => match disks::erase(&disk, label) {
            Ok(()) => {
                state.job = disks::job();
                ui.request_frame();
                String::new()
            }
            Err(e) => String::from(failure(e)),
        },
        AdminAnswer::Cancelled => String::new(),
        AdminAnswer::Refused => String::from("Approval could not be asked"),
    };
}

/// The box over the window while a disk is erased; it cannot be cancelled. Call last in the frame.
fn working(ui: &mut Ui, state: &State) {
    let Some(job) = state.job else { return };
    let Some(disk) = state.disks.iter().find(|d| d.id == job.disk) else { return };
    let title = format!("Erasing {}", words::heading(disk, &disk.name));
    let advice = if disk.external { "Do not remove the drive." } else { "Do not turn off the computer." };
    // the steps done of five: the start and the kernel's phases 1 to 4
    let percent = i32::from(job.phase.min(4)) * 20;
    let height = theme::CTRL_H + theme::SP2 + MESSAGE_H;
    ui.form_window("Disks", &title, theme::FORM_W, height, &[], false, |ui| {
        ui.meter_columns(0, theme::CTRL_H, "", percent, &format!("{}%", percent), theme::pink());
        let w = ui.width_available();
        let r = ui.place(w, MESSAGE_H);
        ui.canvas().text(Font::Body, r.x, r.y, advice, theme::text2());
        // where a dialog has its buttons
        ui.row(|ui| {
            ui.push_right(ui.button_width("Cancel"));
            ui.button_enabled("Cancel", false);
        });
    });
}

/// What the check of a volume of the selected disk found, or how far it is; empty when there is none.
fn check_text(ui: &mut Ui, state: &mut State) -> String {
    if state.check.as_ref().is_some_and(|c| c.state == CheckState::Running) {
        state.check = disks::check_state();
        ui.request_frame_in(200);
    }
    let Some(c) = &state.check else { return String::new() };
    let here = if c.at == "/" {
        state.disk().is_some_and(|d| d.system)
    } else {
        state.parts.as_ref().is_ok_and(|parts| parts.iter().any(|p| p.mounted.as_deref() == Some(c.at.as_str())))
    };
    if !here {
        return String::new();
    }
    // the volume by its name, not by where it is mounted
    let name = if c.at == "/" { "System" } else { c.at.rsplit('/').next().unwrap_or_default() };
    match c.state {
        CheckState::Running => format!("Checking {}: {} blocks...", name, c.verified),
        CheckState::Done if c.damaged == 0 => format!("{}: no errors", name),
        CheckState::Done => format!("{}: {} damaged blocks, named in the log", name, c.damaged),
        CheckState::Cancelled => format!("{}: check stopped", name),
        CheckState::Failed => format!("{}: not all checked, see the log", name),
    }
}

/// Follows the running erase; "Erasing" while it runs, else empty.
fn erase_text(ui: &mut Ui, state: &mut State) -> String {
    if state.job.is_none() {
        return String::new();
    }
    let now = disks::job();
    match now {
        Some(j) if j.running => {
            state.job = now;
            ui.request_frame_in(200);
            String::from("Erasing")
        }
        _ => {
            state.notice = match now {
                Some(j) if j.error == 0 => String::from("The disk was erased"),
                _ => String::from("Erasing failed; the disk shows what is left"),
            };
            state.job = None;
            reload(state);
            ui.request_frame();
            String::new()
        }
    }
}

/// The status bar: what is going on, why the disk is locked or else what it holds.
fn status(ui: &mut Ui, state: &mut State) {
    let mut text = erase_text(ui, state);
    let check = check_text(ui, state);
    if text.is_empty() {
        text = if !state.notice.is_empty() { state.notice.clone() } else { check };
    }
    if text.is_empty() {
        text = String::from(state.disk().map_or("", locked_because));
    }
    let mounted = state.parts.as_ref().is_ok_and(|p| p.iter().any(|p| p.mounted.is_some()));
    if text.is_empty() && mounted && state.tab == 0 {
        text = String::from("Eject its volumes to erase it");
    }
    if text.is_empty() {
        let system = state.disk().is_some_and(|d| d.system);
        text = match (state.tab, state.parts.as_ref()) {
            (1, _) if system && state.usage.running() => String::from("Counting..."),
            (1, _) if system => counted(state.usage.items.len(), "folder"),
            (0, Ok(parts)) => counted(parts.len(), "volume"),
            _ => String::new(),
        };
    }
    ui.status_bar(&text);
}

fn counted(n: usize, what: &str) -> String {
    format!("{} {}{}", n, what, if n == 1 { "" } else { "s" })
}

/// The page beside the column: the volumes of the selected disk, or what uses the system volume.
fn page(ui: &mut Ui, state: &mut State) {
    ui.scroll_area(FILL, |ui| {
        let Some(disk) = state.disk().cloned() else { return };
        if state.tab == 0 {
            let name = state.selected.and_then(|i| words::short_names(&state.disks).into_iter().nth(i)).unwrap_or_default();
            let rows = state.rows();
            let before = state.part_row;
            volumes::page(ui, &disk, &name, rows.as_deref(), &mut state.part_row, state.volume, state.check.as_ref());
            if state.part_row != before {
                // the toolbar above was drawn for the row selected before
                ui.request_frame();
            }
        } else if disk.system {
            usage::page(ui, &state.usage, state.volume, &mut state.usage_row);
        } else {
            ui.spacer(volumes::BLOCK_GAP);
            let w = ui.width_available();
            let line = ui.place(w, theme::ROW_H);
            ui.canvas().text(meokit::gfx::Font::Body, line.x + volumes::SIDE, line.y, "Only the system disk is counted.", theme::text2());
        }
    });
}

fn run(_args: Vec<String>) {
    let mut state = State::load(None);
    ui::run("Disks", WINDOW_W, WINDOW_H, |ui| {
        ui.reserve_bottom(theme::STATUS_BAR_H);
        ui.edge_to_edge();
        // no menus: the window has no strip under its title bar
        ui.menubar("Disks", &[]);
        if ui.ctrl_key('r') && !ui.modal_open() {
            state.notice.clear();
            reload(&mut state);
        }
        if state.usage.running() {
            state.usage.step();
            ui.request_frame();
        }
        if state.disks.is_empty() {
            ui.label("No disks.");
            return;
        }
        toolbar(ui, &mut state);
        let shared = RefCell::new(&mut state);
        ui.columns(LEFT_W, |ui| column(ui, &mut shared.borrow_mut()), |ui| page(ui, &mut shared.borrow_mut()));
        status(ui, &mut state);
        confirm_erase(ui, &mut state);
        working(ui, &state);
    });
}

meokit::app!(run);
