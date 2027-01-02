//! Files and the drives (docs/ui/ui-guide.md, "Files"): their rows in the sidebar, mounting and ejecting, and
//! what happens to the window when one goes. The list itself is crate::drives.

use super::*;
use crate::apps::info;
use crate::drives;
use crate::drives_rules::{self as rules, within, Drive};
use alloc::sync::Arc;
use core::sync::atomic::{AtomicI32, Ordering};
use meokit::disks;
use meokit::thread;
use meokit::ui::RowMark;

/// An eject that has not answered yet; every other answer is 0 or a negative errno.
const PENDING: i32 = 1;

struct Ejecting {
    disk: u32,
    name: String,
    result: Arc<AtomicI32>,
    /// Waited for when the program ends, so that a write is not cut off.
    _thread: Option<thread::JoinHandle>,
}

/// What a drive was to be mounted for.
#[derive(Clone, Copy)]
enum Then {
    Open,
    Tab,
    Info,
}

/// What has to be said in a dialog.
pub(super) enum Notice {
    InUse { disk: u32, name: String, line: &'static str },
    Removed { name: String, line: String },
    Unwritten { name: String },
}

#[derive(Default)]
pub(super) struct Drives {
    pub list: Vec<Drive>,
    asking: drives::Asking,
    /// What is to be done with the drive being mounted.
    then: Option<((u32, u32), Then)>,
    /// The folder on a drive is to be looked at again once it is known to be there.
    pub refresh_due: bool,
    /// `drives::changes` when the list was read.
    seen: Option<u32>,
    ejecting: Option<Ejecting>,
    /// The disks this window ejected: that they go is no news.
    ejected_here: Vec<u32>,
    pub notice: Option<Notice>,
}

impl State {
    /// In every frame, before the folder is looked at: read the drives again when something came or went.
    pub(super) fn follow_drives(&mut self, ui: &mut Ui, got_focus: bool) {
        self.follow_eject();
        let changes = drives::changes();
        if got_focus || self.drives.seen != Some(changes) {
            self.drives.seen = Some(changes);
            self.drives.asking.ask();
        }
        self.take_drives(ui);
    }

    /// Take over a list that was read, and do what waited for it.
    fn take_drives(&mut self, ui: &mut Ui) {
        let Some((answer, mounted)) = self.drives.asking.take() else { return };
        let before = core::mem::replace(&mut self.drives.list, answer.list);
        for root in rules::gone(&before, &self.drives.list) {
            let Some(drive) = before.iter().find(|d| d.at.as_deref() == Some(root.as_str())) else { continue };
            self.drive_left(drive, &root);
        }
        if let Some((key, then)) = self.drives.then.filter(|t| mounted == Some(t.0)) {
            self.drives.then = None;
            self.mounted(ui, key, then, answer.mounted);
        }
        if !self.drives.asking.pending() && core::mem::take(&mut self.drives.refresh_due) {
            self.folder.refresh();
        }
        ui.request_frame();
    }

    /// Is the folder shown on a drive that may have left since the list was read?
    pub(super) fn drive_in_doubt(&self) -> bool {
        self.drives.asking.pending() && self.folder.dir.starts_with("/volumes/")
    }

    /// The volume at `root` is no longer there.
    fn drive_left(&mut self, drive: &Drive, root: &str) {
        if !self.drives.ejected_here.contains(&drive.disk) {
            if let Some((left, all, moves)) = self.transfers.lost(root).filter(|l| l.0 > 0) {
                let word = if moves { "moved" } else { "copied" };
                let line = format!("{} of {} item{} not {}.", left, all, if all == 1 { " was" } else { "s were" }, word);
                self.drives.notice = Some(Notice::Removed { name: drive_name(drive), line });
                // the dialog says it: the Copying window does not say it again
                self.transfers.dismiss(root);
            }
        }
        for tab in self.strip.tabs.iter_mut().flatten() {
            tab.place.forget_under(root);
        }
        self.folder.forget_under(root);
        if !self.folder.gone && within(&self.folder.dir, root) {
            self.close_what_belongs_to_the_folder();
            self.previews.release();
            self.folder.lose();
        }
    }

    /// The drive the folder shown is on.
    pub(super) fn current_drive(&self) -> Option<&Drive> {
        if self.folder.gone || self.folder.in_place() {
            None
        } else {
            rules::holding(&self.drives.list, &self.folder.dir)
        }
    }

    /// May nothing be changed in the folder shown?
    pub(super) fn read_only(&self) -> bool {
        self.current_drive().is_some_and(|d| d.readonly)
    }

    /// The marks of the sidebar's rows: eject on a mounted drive, the still clock while it is written to.
    pub(super) fn drive_marks(&self, sidebar: &Sidebar, rows: usize) -> Vec<RowMark> {
        let mut marks = alloc::vec![RowMark::None; rows];
        for &(row, (disk, part)) in &sidebar.drives {
            let Some(drive) = self.drives.list.iter().find(|d| (d.disk, d.part) == (disk, part)) else { continue };
            let Some(at) = &drive.at else { continue };
            let busy = self.drives.ejecting.as_ref().is_some_and(|e| e.disk == disk) || self.transfers.writes(at);
            if let Some(mark) = marks.get_mut(row) {
                *mark = if busy { RowMark::Still("clock") } else { RowMark::Button("eject") };
            }
        }
        marks
    }

    /// Is something being written to this disk, or is it on its way out?
    pub(super) fn disk_busy(&self, disk: u32) -> bool {
        let writes = |d: &Drive| d.disk == disk && d.at.as_deref().is_some_and(|at| self.transfers.writes(at));
        self.drives.ejecting.is_some() || self.drives.list.iter().any(writes)
    }

    /// Do `then` with a drive, mounting it first, in a thread, when it is not.
    fn with_drive(&mut self, ui: &mut Ui, key: (u32, u32), then: Then) {
        let Some(drive) = self.drives.list.iter().find(|d| (d.disk, d.part) == key) else { return };
        match drive.at.clone() {
            Some(at) => self.go(ui, &at, then),
            None => {
                if self.drives.asking.mount(key) {
                    self.drives.ejected_here.retain(|&d| d != key.0);
                    self.drives.then = Some((key, then));
                }
            }
        }
        ui.request_frame();
    }

    /// The mount that was waited for has answered.
    fn mounted(&mut self, ui: &mut Ui, key: (u32, u32), then: Then, answer: i32) {
        let Some(drive) = self.drives.list.iter().find(|d| (d.disk, d.part) == key).cloned() else { return };
        // "busy" (-16): another window or Disks has just mounted it
        match answer {
            0 | -16 => {
                if let Some(at) = drive.at {
                    self.go(ui, &at, then);
                }
            }
            -12 => self.folder.fail(String::from("Too many drives are open")),
            _ => self.folder.fail(format!("{} could not be opened", drive_name(&drive))),
        }
    }

    fn go(&mut self, ui: &mut Ui, at: &str, then: Then) {
        match then {
            Then::Open => {
                self.missing = None;
                self.folder.navigate(at);
                self.folder.focus_table = true;
            }
            Then::Tab => self.open_in_tab(ui, at),
            Then::Info => self.info_of_drive(at),
        }
    }

    /// Go to a drive.
    pub(super) fn open_drive(&mut self, ui: &mut Ui, key: (u32, u32)) {
        self.with_drive(ui, key, Then::Open);
        self.folder.focus_table = true;
    }

    /// Eject every mounted volume of `disk`. The window leaves the drive first.
    pub(super) fn eject(&mut self, ui: &mut Ui, disk: u32) {
        if self.drives.ejecting.is_some() {
            return;
        }
        let mounted: Vec<Drive> = self.drives.list.iter().filter(|d| d.disk == disk && d.at.is_some()).cloned().collect();
        let Some(first) = mounted.first() else { return };
        let name = drive_name(first);
        let roots: Vec<String> = mounted.iter().filter_map(|d| d.at.clone()).collect();
        ui.request_frame();
        if roots.iter().any(|r| self.transfers.touches(r)) {
            self.drives.notice = Some(Notice::InUse { disk, name, line: "Wait for the copy to end, then try again." });
            return;
        }
        self.leave_drive(&roots);
        let parts: Vec<u32> = mounted.iter().map(|d| d.part).collect();
        let result = Arc::new(AtomicI32::new(PENDING));
        let answer = result.clone();
        let work = move || {
            let r = parts.iter().try_for_each(|&part| disks::unmount(disk, part));
            answer.store(r.err().unwrap_or(0), Ordering::Release);
            meokit::ui::wake_windows();
        };
        let thread = match thread::spawn(work) {
            Ok(thread) => Some(thread),
            Err(_) => {
                self.folder.fail(format!("{} could not be ejected", name));
                return;
            }
        };
        self.drives.ejected_here.push(disk);
        self.drives.ejecting = Some(Ejecting { disk, name, result, _thread: thread });
    }

    /// Every tab in one of these folders goes home, and nothing of this window holds a file there.
    fn leave_drive(&mut self, roots: &[String]) {
        let on = |dir: &str| roots.iter().any(|r| within(dir, r));
        let home = self.folder.home.clone();
        let fresh = self.folder.new_place(&home);
        for tab in self.strip.tabs.iter_mut().flatten() {
            if on(&tab.place.dir) {
                tab.place = fresh.clone();
                tab.before = None;
                tab.trash.clear();
            } else {
                roots.iter().for_each(|r| tab.place.forget_under(r));
            }
        }
        let leaving = on(&self.folder.dir);
        roots.iter().for_each(|r| self.folder.forget_under(r));
        if leaving {
            self.close_what_belongs_to_the_folder();
            self.folder.navigate(&home);
        }
        self.preview.close();
        self.previews.release();
        self.share = None;
    }

    fn follow_eject(&mut self) {
        let Some(ejecting) = &self.drives.ejecting else { return };
        let answer = ejecting.result.load(Ordering::Acquire);
        if answer == PENDING {
            return;
        }
        let Some(ejecting) = self.drives.ejecting.take() else { return };
        let (disk, name) = (ejecting.disk, ejecting.name);
        match answer {
            // done, or it was not mounted or not there any more
            0 | -22 | -19 => {}
            -16 => {
                self.drives.ejected_here.retain(|&d| d != disk);
                self.drives.notice = Some(Notice::InUse { disk, name, line: "Close its files, then try again." });
            }
            // unmounted all the same
            _ => self.drives.notice = Some(Notice::Unwritten { name }),
        }
        self.drives.asking.ask();
    }

    pub(super) fn drive_notice(&mut self, ui: &mut Ui) {
        let Some(notice) = self.drives.notice.take() else { return };
        let (answer, again) = match &notice {
            Notice::InUse { disk, name, line } => (ui.dialog(&format!("{} is in use", name), line, &["Cancel", "Try again"]), Some(*disk)),
            Notice::Removed { name, line } => (ui.dialog(&format!("{} was removed", name), line, &["OK"]), None),
            Notice::Unwritten { name } => {
                let line = "The last changes could not be written. They may not be on the drive.";
                (ui.dialog(&format!("{} was ejected", name), line, &["OK"]), None)
            }
        };
        match (answer, again) {
            (None, _) => self.drives.notice = Some(notice),
            (Some(1), Some(disk)) => self.eject(ui, disk),
            _ => {
                self.folder.focus_table = true;
                ui.request_frame();
            }
        }
    }

    /// The Info window of the drive mounted at `at`.
    pub(super) fn info_of_drive(&mut self, at: &str) {
        if info::open(&[at]).is_err() {
            self.folder.fail(String::from("Info could not be opened"));
        }
    }

    /// The menu of a drive's row.
    pub(super) fn drive_menu(&mut self, ui: &mut Ui, x: i32, y: i32, key: (u32, u32)) {
        let mounted = self.drives.list.iter().any(|d| (d.disk, d.part) == key && d.at.is_some());
        let tab = if self.strip.tabs.is_full() { "!Open in new tab" } else { "Open in new tab" };
        let eject = if mounted && !self.disk_busy(key.0) { "Eject\tLeader+E" } else { "!Eject\tLeader+E" };
        let info = if mounted { "Info\tCtrl+I" } else { "!Info\tCtrl+I" };
        let mut choice = ui.popup_menu(x, y, &["Open", tab, "-", eject, "-", info]);
        // the keys the menu shows act on its drive while it is open
        if mounted && ui.key_pressed().is_some_and(|k| k.mods & MOD_CTRL != 0 && k.code == 'i' as u32) {
            choice = Some(Some(5));
        } else if mounted && !self.disk_busy(key.0) && ui.key_pressed().is_some_and(|k| k.mods & MOD_LEADER != 0 && k.code == 'e' as u32) {
            choice = Some(Some(3));
        }
        let Some(choice) = choice else { return };
        self.modal = Modal::None;
        self.folder.focus_table = true;
        match choice {
            Some(0) => self.open_drive(ui, key),
            Some(1) => self.with_drive(ui, key, Then::Tab),
            Some(3) => self.eject(ui, key.0),
            Some(5) => self.with_drive(ui, key, Then::Info),
            _ => {}
        }
        ui.request_frame();
    }
}

/// A drive's name as it is shown: the label is the disk's own text.
fn drive_name(drive: &Drive) -> String {
    crate::files_rules::drawn(&drive.label)
}
