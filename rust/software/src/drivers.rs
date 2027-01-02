//! Software's Drivers tab (docs/drivers/missing-drivers.md): the devices of this computer that have no driver, and the
//! installed drivers that wait for a restart or did not start; and the graphics card whose GPU desktop needs a
//! package. One state and at most one button for each, and "Add file" for a driver or firmware file of one's own. The work
//! is pkgcore's (`drivers`), in a thread as for the repositories; this file is only what is shown.

use crate::task::Task;
use crate::{failed, meter, write, METER_ROW_H};
use pkgcore::{drivers, firmware};
use meokit::chooser::{self, Answer, Chooser, Filter};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::gfx::Font;
use meokit::settings;
use meokit::theme::{self, BORDER, HEAD_H, ROW_GAP, STATUS_BAR_H};
use meokit::theme_tokens::DS_ACTION_ROW_H as ROW_H;
use meokit::ui::{fit_text, Rect, Ui};

const POLL_MS: u32 = 200;
/// The look at a GPU desktop that is starting.
const STARTING_MS: u32 = 2000;
/// The columns, 8 px apart and from the sides: Device (the rest), ID, State, the action.
const GAP: i32 = 8;
const ID_W: i32 = 112;
const STATE_W: i32 = 152;
const ACTION_W: i32 = 72;
/// The dot before a state, and from it to the text.
const DOT: i32 = 8;
const DOT_GAP: i32 = 6;

#[derive(Clone, Copy, PartialEq)]
enum State {
    Available,
    Unsupported,
    Unknown,
    Restart,
    Failed,
    Starting,
    /// A driver waits for a firmware file.
    Firmware,
}

struct Row {
    state: State,
    /// What the lists call the driver; "" for a device without one.
    name: String,
    title: String,
    id: String,
    /// Why it cannot be checked or did not start.
    why: String,
    /// The added repository that offers it, id and name; "" for MeoOS's.
    source: (String, String),
}

/// A download and install that runs: the driver's title.
struct Install {
    title: String,
    task: Task<Result<(), String>>,
}

#[derive(Default)]
pub struct Drivers {
    rows: Vec<Row>,
    /// Why there is no list of devices at all.
    error: String,
    asked: bool,
    answered: bool,
    list: Option<Task<Result<Vec<drivers::Row>, String>>>,
    removing: Option<(String, Task<Result<(), String>>)>,
    install: Option<Install>,
    /// A driver file that is being installed, and the drivers installed from files so far.
    adding: Option<(String, Task<Result<drivers::LocalDriver, String>>)>,
    local: Vec<drivers::LocalDriver>,
    confirm_restart: bool,
    /// The open file dialog, and the driver of the row it was opened from (None: the button of the list).
    choosing: Option<(Option<String>, Chooser)>,
    /// When the GPU desktop that is starting was last looked at.
    looked: u32,
}

fn row(r: drivers::Row) -> Row {
    use drivers::Row::*;
    let none = (String::new(), String::new());
    let (state, name, title, id, why, source) = match r {
        // the device's kind is what its row is called
        Available { id, kind, driver } => {
            (State::Available, driver.name, kind, id, String::new(), (driver.source.id, driver.source.name))
        }
        Unsupported { id, kind } => (State::Unsupported, String::new(), kind, id, String::new(), none),
        Unknown { id, kind, why } => (State::Unknown, String::new(), kind, id, why, none),
        Restart { name, title, .. } => (State::Restart, name, title, String::new(), String::new(), none),
        // what the system says about the GPU desktop is for the log; the window says what it means
        Failed { name, title, why } => {
            let why = if drivers::is_package(&name) {
                String::from("Graphics did not start. The desktop works without it.")
            } else {
                why
            };
            (State::Failed, name, title, String::new(), why, none)
        }
        Graphics { id, kind, package } => (State::Available, package.id, kind, id, String::new(), none),
        Starting { id, kind } => (State::Starting, String::new(), kind, id, String::new(), none),
        Firmware { id, kind, driver, file } => {
            let why = format!("Needs {file}. Download it, then add it here.");
            (State::Firmware, driver, kind, id, why, none)
        }
        Added { id, kind } => (State::Restart, String::new(), kind, id, String::new(), none),
    };
    Row { state, name, title, id, why, source }
}

impl Drivers {
    /// The tab was chosen: look again, a driver may have been installed elsewhere.
    pub fn entered(&mut self) {
        self.asked = false;
    }

    fn busy(&self) -> bool {
        self.list.is_some() || self.removing.is_some() || self.install.is_some() || self.choosing.is_some() || self.adding.is_some()
    }

    fn follow(&mut self, ui: &mut Ui) {
        if let Some(rows) = self.list.as_mut().and_then(Task::take) {
            self.list = None;
            match rows {
                Ok(rows) => (self.rows, self.error) = (rows.into_iter().map(row).collect(), String::new()),
                Err(why) => (self.rows, self.error) = (Vec::new(), why),
            }
            self.answered = true;
        }
        if let Some(result) = self.removing.as_mut().and_then(|(_, task)| task.take()) {
            let Some((title, _)) = self.removing.take() else { return };
            if let Err(why) = result {
                failed(ui, "remove", &title, &why);
            }
            self.asked = false;
        }
    }

    /// Returns (title, done, total) while an install runs, and says why one failed.
    fn follow_install(&mut self, ui: &mut Ui) -> Option<(String, u32, u32)> {
        let job = self.install.as_mut()?;
        let Some(result) = job.task.take() else {
            let (done, total) = job.task.progress();
            return Some((job.title.clone(), done as u32, total as u32));
        };
        let title = self.install.take()?.title;
        if let Err(why) = result {
            failed(ui, "install", &title, &why);
        }
        self.asked = false;
        None
    }

    fn press(&mut self, at: usize) {
        let (state, name, title, source) = match self.rows.get(at) {
            Some(r) => (r.state, r.name.clone(), r.title.clone(), r.source.0.clone()),
            None => return,
        };
        match state {
            State::Available => {
                let task = Task::start(move |meter| {
                    drivers::install(&name, &source, &mut |done, total| meter.report(done, total))
                });
                self.install = task.map(|task| Install { title, task });
            }
            State::Unknown => self.asked = false,
            State::Restart => self.confirm_restart = true,
            State::Failed => self.removing = Task::start(move |_| drivers::remove(&name)).map(|task| (title, task)),
            State::Unsupported | State::Starting | State::Firmware => {}     // Firmware: choose(), it needs the window
        }
    }

    fn choose(&mut self, ui: &mut Ui, driver: Option<String>) {
        match chooser::choose_open(ui, Filter::All, "") {
            Ok(chooser) => self.choosing = Some((driver, chooser)),
            Err(_) => failed(ui, "add", "the file", "the file dialog did not open"),
        }
    }

    /// Takes the dialog's answer and installs what was picked, in a thread as the other installs: a driver module
    /// by its ending, anything else as firmware a driver asked for.
    fn follow_chooser(&mut self, ui: &mut Ui) {
        if let Some(result) = self.adding.as_mut().and_then(|(_, task)| task.take()) {
            let Some((title, _)) = self.adding.take() else { return };
            match result {
                Ok(driver) => self.local.push(driver),
                Err(why) => failed(ui, "install", &title, &why),
            }
            self.asked = false;
        }
        let Some(answer) = self.choosing.as_mut().and_then(|(_, c)| c.poll(ui)) else { return };
        let Some((driver, _)) = self.choosing.take() else { return };
        let Answer::Chosen(choice) = answer else { return };
        let path = String::from(choice.path());
        let title = String::from(path.rsplit('/').next().unwrap_or(""));
        if title.ends_with(".kmod") {
            self.adding = Task::start(move |_| drivers::install_file(&path)).map(|task| (title, task));
            return;
        }
        let task = Task::start(move |_| {
            let name = firmware::name_for(driver.as_deref(), &path)?;
            firmware::install(&path, &name)
        });
        self.install = task.map(|task| Install { title, task });
    }

    /// One frame of the tab, from `top` of the window's content to the status bar.
    pub fn frame(&mut self, ui: &mut Ui, top: i32) {
        self.follow(ui);
        self.follow_chooser(ui);
        let running = self.follow_install(ui);
        let starting = self.rows.iter().any(|r| r.state == State::Starting);
        if starting && !self.busy() && meokit::sys::now_ms().wrapping_sub(self.looked) >= STARTING_MS {
            self.looked = meokit::sys::now_ms();
            self.asked = drivers::graphics_starting();      // ended: ask for all rows again
        }
        if !self.asked && !self.busy() {
            self.asked = true;
            let local = self.local.clone();
            self.list = Task::start(move |_| drivers::rows_with(&local));
            if self.list.is_none() {
                (self.error, self.answered) = (String::from("Out of memory"), true);
            }
        }
        if self.confirm_restart {
            match ui.dialog("Restart now?", "Open apps are closed first.", &["Cancel", "Restart"]) {
                Some(1) => {
                    self.confirm_restart = false;
                    settings::power_request(true);
                }
                Some(_) => self.confirm_restart = false,
                None => {}
            }
        }
        // the meter is for a download; a repository in a folder has none, and the status bar says what goes on
        let download = running.as_ref().filter(|(_, _, total)| *total > 0);
        let (w, h) = (ui.canvas().w, ui.canvas().h);
        let action_x = w - GAP - ACTION_W;
        let state_x = action_x - GAP - STATE_W;
        let id_x = state_x - GAP - ID_W;
        let dim = theme::text2();
        let head_y = top + HEAD_H / 2;
        write(ui, GAP, head_y, Font::Body, "Device", dim);
        write(ui, id_x, head_y, Font::Body, "ID", dim);
        write(ui, state_x, head_y, Font::Body, "State", dim);
        ui.canvas().fill(0, top + HEAD_H, w, BORDER, theme::line());

        let foot = if download.is_some() { BORDER + METER_ROW_H } else { 0 };
        let area = Rect { x: 0, y: top + HEAD_H + BORDER, w, h: (h - top - HEAD_H - BORDER - STATUS_BAR_H - foot).max(0) };
        let first = ui.scroll_rows(area, ROW_H, self.rows.len());
        let enabled = !self.busy() && !self.confirm_restart;
        let mut pressed = None;
        let mut add = false;
        ui.row_h(HEAD_H, |ui| {
            ui.spacer(action_x - ROW_GAP);
            add = ui.button_w("Add file", ACTION_W, false, enabled);
        });
        ui.spacer(area.y - top - HEAD_H);
        for (i, r) in self.rows.iter().enumerate().skip(first).take((area.h / ROW_H) as usize) {
            let (text, color, action) = match r.state {
                State::Available => ("Driver available", theme::green(), Some("Install")),
                State::Unsupported => ("Not supported yet", theme::text2(), None),
                State::Unknown => ("Cannot check", theme::yellow(), Some("Try again")),
                State::Restart => ("Restart to finish", theme::yellow(), Some("Restart")),
                State::Failed => ("Did not start", theme::red(), Some("Remove")),
                State::Starting => ("Starting", theme::yellow(), None),
                State::Firmware => ("Needs firmware", theme::yellow(), Some("Add file")),
            };
            ui.row_h(ROW_H, |ui| {
                let y = ui.place(0, ROW_H).y + ROW_H / 2;
                write(ui, GAP, y, Font::Body, &fit_text(Font::Body, &r.title, id_x - 2 * GAP), theme::fg());
                write(ui, id_x, y, Font::Body, &fit_text(Font::Body, &r.id, ID_W), dim);
                ui.canvas().rrect(state_x, y - DOT / 2, DOT, DOT, DOT / 2, color);
                let text = fit_text(Font::Body, text, STATE_W - DOT - DOT_GAP);
                write(ui, state_x + DOT + DOT_GAP, y, Font::Body, &text, theme::fg());
                if let Some(label) = action {
                    ui.spacer(action_x - ROW_GAP);
                    if ui.button_w(label, ACTION_W, true, enabled) {
                        pressed = Some(i);
                    }
                }
            });
        }
        if let Some(i) = pressed {
            if self.rows[i].state == State::Firmware {
                let driver = self.rows[i].name.clone();
                self.choose(ui, Some(driver));
            } else {
                self.press(i);
            }
            ui.request_frame();
        }
        if add {
            self.choose(ui, None);
            ui.request_frame();
        }
        // the first reason is enough: a list that cannot be had has the same one for every device
        let why = self.rows.iter().map(|r| r.why.as_str()).find(|w| !w.is_empty()).unwrap_or("");
        let from = self.rows.iter().map(|r| r.source.1.as_str()).find(|n| !n.is_empty()).unwrap_or("");
        let status = match &running {
            Some((title, _, 0)) => format!("Installing {title}..."),
            _ if self.list.is_some() => String::from("Checking..."),
            _ if !self.error.is_empty() => self.error.clone(),
            _ if self.rows.iter().any(|r| r.state == State::Unknown) => format!("{why}. Add a file from a USB stick."),
            _ if !why.is_empty() => String::from(why),
            _ if !from.is_empty() => format!("A driver is from {from}. Not checked by MeoOS."),
            _ if self.answered && self.rows.is_empty() => String::from("Every device has a driver"),
            _ => String::new(),
        };
        ui.status_bar(&fit_text(Font::Small, &status, w - 2 * GAP));
        if let Some((title, done, total)) = download {
            meter(ui, &format!("Installing {title}"), *done, *total);
        }
        if self.busy() {
            ui.request_frame_in(POLL_MS);
        } else if starting {
            ui.request_frame_in(STARTING_MS);
        }
    }
}
