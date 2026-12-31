//! The questions asked in the main window: the scope of a change to a repeating event, deleting, importing,
//! removing cancelled events and exporting.

use super::state::{Item, State};
use alloc::boxed::Box;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use calcore::edit::{Draft, Scope};
use calcore::event::Calendar;
use meokit::gfx::{font_height, Font};
use meokit::ui::{fit_text, theme, Ui};
use meokit::chooser::{self, Answer, Chooser, Filter};
use meokit::process;

/// The width of the question with three choices and Cancel, and of the import and export sheets.
const SCOPE_W: i32 = 400;
const FORM_W: i32 = theme::FORM_W;
/// Room for a file's name in the question of an import.
const NAME_W: i32 = 200;
const LABEL_W: i32 = 48;

/// What is being asked; the target is captured when the question opens.
pub enum Modal {
    None,
    Scope { item: Item, change: Option<(Draft, usize)> },
    DeleteEvent(Item),
    DeleteCalendar(usize),
    CalendarMenu(usize, i32, i32),
    /// The file chooser, asking what to import; it is started in the first frame.
    PickImport(Option<Chooser>),
    /// Which calendar the new events of a file go into; `name` is the file's, if it has one.
    ImportInto { file: Box<Calendar>, name: String, into: usize, error: String },
    /// A file that could not be taken in.
    ImportFailed(String),
    /// A cancellation: whether to remove the `count` events it names, the first of them called `title`.
    Cancelled { file: Box<Calendar>, title: String, count: usize },
    /// Which calendar to export.
    ExportFrom { calendar: usize },
    /// The file chooser, asking where to save calendar `calendar`; `error` says why the last try failed.
    PickExport { calendar: usize, chooser: Option<Chooser> },
    ExportFailed { calendar: usize, error: String },
    /// The context menu of a view; `timed` says that `start` names a time and not only a day.
    GridMenu { x: i32, y: i32, start: i64, timed: bool },
}

/// What the context menu of a view asks the app to do.
pub enum Menu {
    New(i64, bool),
    Today,
    Paste(i64, bool),
    /// The file chosen for File > Import.
    Import(String),
}

/// The question of which calendar `file` goes into. One event is offered calendar `preferred`, a file of
/// several a new calendar.
pub fn import(file: Calendar, name: &str, preferred: usize) -> Modal {
    let into = if is_one_event(&file) { preferred + 1 } else { 0 };
    Modal::ImportInto { file: Box::new(file), name: name.into(), into, error: String::new() }
}

/// One event, with the changed occurrences of it if it repeats: an invitation, not an import.
fn is_one_event(file: &Calendar) -> bool {
    match file.events.split_first() {
        Some((first, rest)) => rest.iter().all(|e| !first.uid.is_empty() && e.uid == first.uid),
        None => false,
    }
}

/// A row of a sheet: a label and a control.
fn row(ui: &mut Ui, label: &str, f: impl FnOnce(&mut Ui)) {
    ui.row(|ui| {
        let r = ui.place(LABEL_W, theme::CTRL_H);
        ui.canvas().text(Font::Small, r.x, r.y + (r.h - font_height(Font::Small)) / 2, label, theme::text2());
        f(ui);
    });
}

/// Shows the question that stands and acts on the answer. Call last in the frame.
pub fn show(ui: &mut Ui, state: &mut State, modal: &mut Modal, can_paste: bool) -> Option<Menu> {
    let mut chosen = None;
    let next = match core::mem::replace(modal, Modal::None) {
        Modal::None => Modal::None,
        Modal::Scope { item, change } => {
            let question = if change.is_some() { "Change this repeating event?" } else { "Delete this repeating event?" };
            // the narrowest choice last: it is the one Enter presses
            let buttons = ["Cancel", "All events", "This and later", "Only this"];
            let window = String::from(state.title(&item));
            let answer = ui.form_dialog(&window, question, SCOPE_W, 0, &buttons, change.is_none(), |_| {});
            let scope = match answer {
                Some(1) => Some(Scope::All),
                Some(2) => Some(Scope::Following),
                Some(3) => Some(Scope::One),
                _ => None,
            };
            match (scope, answer, change) {
                (Some(scope), _, Some((draft, into))) => {
                    state.save_event(Some(item), scope, &draft, into);
                    Modal::None
                }
                (Some(scope), _, None) => {
                    state.delete(item, scope);
                    Modal::None
                }
                (None, Some(_), _) => Modal::None,
                (None, None, change) => Modal::Scope { item, change },
            }
        }
        Modal::DeleteEvent(item) => {
            let question = format!("Delete \"{}\"?", state.title(&item));
            match ui.dialog_danger(&question, "This cannot be undone.", &["Cancel", "Delete"]) {
                Some(1) => {
                    state.delete(item, Scope::All);
                    Modal::None
                }
                Some(_) => Modal::None,
                None => Modal::DeleteEvent(item),
            }
        }
        Modal::DeleteCalendar(i) => {
            let question = format!("Delete calendar \"{}\"?", state.conf.calendars.get(i).map_or("", |e| &e.name));
            match ui.dialog_danger(&question, "Its events are deleted with it.", &["Cancel", "Delete"]) {
                Some(1) => {
                    state.delete_calendar(i);
                    Modal::None
                }
                Some(_) => Modal::None,
                None => Modal::DeleteCalendar(i),
            }
        }
        Modal::CalendarMenu(i, x, y) => {
            let delete = if state.conf.calendars.len() > 1 { "Delete" } else { "!Delete" };
            match ui.popup_menu(x, y, &["Export", delete]) {
                Some(Some(0)) => {
                    ui.request_frame();
                    Modal::PickExport { calendar: i, chooser: None }
                }
                Some(Some(1)) => Modal::DeleteCalendar(i),
                Some(_) => Modal::None,
                None => Modal::CalendarMenu(i, x, y),
            }
        }
        Modal::PickImport(chooser) => match pick(ui, state, chooser, |ui| chooser::choose_open(ui, Filter::All, "")) {
            Picked::Waiting(chooser) => Modal::PickImport(Some(chooser)),
            Picked::File(path) => {
                chosen = Some(Menu::Import(path));
                Modal::None
            }
            Picked::Nothing => Modal::None,
        },
        Modal::ImportInto { file, name, mut into, mut error } => {
            let mut names: Vec<String> = state.conf.calendars.iter().map(|e| e.name.clone()).collect();
            names.insert(0, "New calendar".into());
            let names: Vec<&str> = names.iter().map(String::as_str).collect();
            // the "Into" row, `DIALOG_PAD` above the buttons, and a line for the error while there is one
            let mut body = theme::CTRL_H + theme::DIALOG_PAD - theme::FORM_FOOT;
            if !error.is_empty() {
                body += theme::CTRL_H + theme::SP2;
            }
            let one = is_one_event(&file);
            let (verb, called) = match file.events.first() {
                Some(e) if one => ("Add", if e.summary.is_empty() { "(No title)" } else { &e.summary }),
                Some(e) if name.is_empty() && !e.summary.is_empty() => ("Import", e.summary.as_str()),
                _ => ("Import", name.as_str()),
            };
            let question = format!("{verb} \"{}\"?", fit_text(Font::Bold, called, NAME_W));
            let answer = ui.form_dialog("Calendar", &question, FORM_W, body, &["Cancel", verb], false, |ui| {
                row(ui, "Into", |ui| {
                    ui.dropdown_w(&names, &mut into, 180);
                });
                if !error.is_empty() {
                    ui.colored(&error, theme::text_red());
                }
            });
            match answer {
                Some(1) => match state.import((*file).clone(), into.checked_sub(1), &name) {
                    Ok(done) => {
                        super::report(state, &file, done);
                        ui.request_frame();
                        Modal::None
                    }
                    Err(e) => {
                        error = e;
                        ui.request_frame();
                        Modal::ImportInto { file, name, into, error }
                    }
                },
                Some(_) => Modal::None,
                None => Modal::ImportInto { file, name, into, error },
            }
        }
        Modal::ImportFailed(error) => match ui.dialog("Not imported", &error, &["OK"]) {
            Some(_) => Modal::None,
            None => Modal::ImportFailed(error),
        },
        Modal::Cancelled { file, title, count } => {
            let question = match count {
                1 => String::from("Remove this event?"),
                n => format!("Remove these {n} events?"),
            };
            let message = format!("\"{title}\" was cancelled.");
            match ui.dialog_danger(&question, &message, &["Keep", "Remove"]) {
                Some(1) => {
                    state.cancel(&file);
                    ui.request_frame();
                    Modal::None
                }
                Some(_) => Modal::None,
                None => Modal::Cancelled { file, title, count },
            }
        }
        Modal::ExportFrom { mut calendar } => {
            let names: Vec<&str> = state.conf.calendars.iter().map(|e| e.name.as_str()).collect();
            let body = theme::CTRL_H + theme::SP2;
            let answer = ui.form_dialog("Calendar", "Export", FORM_W, body, &["Cancel", "Export"], false, |ui| {
                row(ui, "From", |ui| {
                    ui.dropdown_w(&names, &mut calendar, 180);
                });
            });
            match answer {
                Some(1) => {
                    ui.request_frame();
                    Modal::PickExport { calendar, chooser: None }
                }
                Some(_) => Modal::None,
                None => Modal::ExportFrom { calendar },
            }
        }
        Modal::PickExport { calendar, chooser } => {
            let file = state.conf.calendars.get(calendar).map_or("calendar.ics", |e| &e.file).to_string();
            match pick(ui, state, chooser, |ui| chooser::choose_save(ui, Filter::All, &file, "")) {
                Picked::Waiting(chooser) => Modal::PickExport { calendar, chooser: Some(chooser) },
                Picked::File(path) => match state.export(calendar, &path) {
                    Ok(()) => Modal::None,
                    Err(error) => {
                        ui.request_frame();
                        Modal::ExportFailed { calendar, error }
                    }
                },
                Picked::Nothing => Modal::None,
            }
        }
        Modal::ExportFailed { calendar, error } => {
            match ui.dialog("Not exported", &error, &["Cancel", "Export"]) {
                Some(1) => {
                    ui.request_frame();
                    Modal::PickExport { calendar, chooser: None }
                }
                Some(_) => Modal::None,
                None => Modal::ExportFailed { calendar, error },
            }
        }
        Modal::GridMenu { x, y, start, timed } => {
            let paste = if can_paste { "Paste" } else { "!Paste" };
            match ui.popup_menu(x, y, &["New event", "Go to today", paste]) {
                Some(pick) => {
                    chosen = match pick {
                        Some(0) => Some(Menu::New(start, timed)),
                        Some(1) => Some(Menu::Today),
                        Some(2) => Some(Menu::Paste(start, timed)),
                        _ => None,
                    };
                    Modal::None
                }
                None => Modal::GridMenu { x, y, start, timed },
            }
        }
    };
    *modal = next;
    chosen
}

enum Picked {
    Waiting(Chooser),
    File(String),
    Nothing,
}

/// One frame of the file chooser: starts it with `start` if it is not open.
fn pick(ui: &mut Ui, state: &mut State, open: Option<Chooser>, start: impl FnOnce(&mut Ui) -> process::Result<Chooser>) -> Picked {
    let mut chooser = match open {
        Some(c) => c,
        None => match start(ui) {
            Ok(c) => c,
            Err(_) => {
                state.error = "Cannot show the file chooser".into();
                ui.request_frame();
                return Picked::Nothing;
            }
        },
    };
    match chooser.poll(ui) {
        None => Picked::Waiting(chooser),
        Some(answer) => {
            ui.request_frame();
            match answer {
                Answer::Chosen(choice) => Picked::File(choice.path().into()),
                Answer::Cancelled => Picked::Nothing,
            }
        }
    }
}
