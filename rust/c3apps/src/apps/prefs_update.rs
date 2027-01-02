//! The Updates page of System Settings: shows the A/B slot state and installs a signed
//! update image from the folder `FOLDER` of the data partition. Everything it shows and does goes through the kernel's
//! update interface (include/update.h, docs/system/updates.md); the installation runs in a kernel task,
//! so the page only polls its progress and never waits for it. Before an installation the system asks
//! for an administrator: the page only names the image, the dialog and the password are the system's.
use meokit::fs;
use meokit::sys;
use meokit::ui::{theme, Ui};
use meokit::ui_extra::ButtonKind;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use pkgcore::update::{self, Last, NotStarted, Progress};

const POLL_MS: u32 = 900;

pub struct Page {
    info: update::Info,
    polled: u32,
    /// The update files of the folder, by name.
    files: Vec<String>,
    selected: usize,
    /// An installation was started here and its outcome is not told yet.
    started: bool,
    was_busy: bool,
    error: String,
    confirm_restart: bool,
}

impl Page {
    pub fn new() -> Page {
        Page {
            info: update::Info::default(),
            polled: 0,
            files: Vec::new(),
            selected: 0,
            started: false,
            was_busy: false,
            error: String::new(),
            confirm_restart: false,
        }
    }

    /// List the update files of the folder again; the selection follows its file by name.
    fn scan(&mut self) {
        let chosen = self.files.get(self.selected).cloned();
        self.files = update::files();
        self.selected = chosen.and_then(|name| self.files.iter().position(|f| *f == name)).unwrap_or(0);
    }

    fn install(&mut self) {
        let Some(f) = self.files.get(self.selected) else { return };
        match update::start(&fs::join(update::FOLDER, f)) {
            Ok(()) => self.started = true,
            Err(NotStarted::Cancelled) => {}
            Err(NotStarted::Why(why)) => self.error = String::from(why),
        }
    }

    pub fn draw(&mut self, ui: &mut Ui) {
        let p = update::progress();
        let busy = matches!(p, Progress::Busy(_));
        let now = sys::now_ms();
        // Poll the state now and then, and at once when an installation starts or ends. The kernel
        // answers from a snapshot, so this never waits for a running installation.
        if self.polled == 0 || now.wrapping_sub(self.polled) > POLL_MS || busy != self.was_busy {
            self.info = update::info();
            if !busy {
                self.scan();
            }
            self.polled = now | 1;
            self.was_busy = busy;
        }
        // the outcome of an installation started here is told once, in a dialog
        match &p {
            Progress::Failed(why) if self.started => {
                self.error = why.clone();
                self.started = false;
            }
            Progress::Done if self.started => {
                self.confirm_restart = true;
                self.started = false;
            }
            _ => {}
        }
        let i = &self.info;
        let slot = i.slot.map_or(String::from("-"), String::from);

        // a system without slots has no name from the updater: the kernel's version then
        let version = if i.supported {
            format!("{}, slot {}", i.name, slot)
        } else {
            let kernel = fs::read_to_string("/proc/version").unwrap_or_default();
            format!("MeoOS {}", kernel.split_whitespace().nth(2).unwrap_or(""))
        };
        let other = if i.other.is_empty() {
            String::from("none")
        } else {
            format!("{}, slot {}", i.other, if slot == "A" { "B" } else { "A" })
        };
        let (status, color) = if !i.supported {
            ("Updates not available", theme::disabled_fg())
        } else if busy {
            ("Installing", theme::teal())
        } else if i.damaged {
            ("Damaged", theme::red())
        } else if i.pending {
            ("Restart to finish", theme::yellow())
        } else if i.trial {
            ("On trial", theme::yellow())
        } else if i.last == Some(Last::RolledBack) {
            ("Rolled back", theme::red())
        } else if i.last == Some(Last::Rejected) {
            ("Not installed", theme::red())
        } else {
            ("Up to date", theme::green())
        };
        let pending = i.pending;
        ui.section("This system", Ui::group_height(3) + if busy { theme::CTRL_H } else { 0 }, |ui| {
            ui.value_row("Version", &version);
            // while an installed system waits for its restart, the other slot holds the next one
            ui.value_row(if pending { "Next system" } else { "Previous system" }, &other);
            ui.status_row("Status", color, status);
            if let Progress::Busy(percent) = p {
                ui.meter_row("Verify", percent as i32, &format!("{percent}%"), theme::green());
            }
        });
        ui.section("Install", Ui::group_height(1), |ui| {
            let mut names: Vec<&str> = self.files.iter().map(|f| f.as_str()).collect();
            if names.is_empty() {
                names.push("No update file");
            }
            ui.label_row("Update file", |ui| {
                ui.dropdown(&names, &mut self.selected);
            });
        });
        let ready = self.info.supported && !busy && !self.info.trial && !self.files.is_empty();
        if ui.footer_row("", &[("Verify and install", ButtonKind::Primary, ready)]) == Some(0) {
            self.install();
        }
    }

    /// Dialogs of the page; call after the page layout so that they cover it.
    pub fn overlay(&mut self, ui: &mut Ui) {
        if !self.error.is_empty() {
            if ui.dialog("Not installed", &self.error, &["OK"]).is_some() {
                self.error.clear();
            }
            return;
        }
        if !self.confirm_restart {
            return;
        }
        match ui.dialog("Restart now?", "Open apps are closed first.", &["Cancel", "Restart"]) {
            Some(1) => {
                self.confirm_restart = false;
                // Ok: asked; the open apps are closing, or the person is being asked
                self.error = String::from(update::restart().err().unwrap_or(""));
            }
            Some(_) => self.confirm_restart = false,
            None => {}
        }
    }
}
