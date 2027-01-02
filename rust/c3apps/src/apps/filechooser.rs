//! Open and Save as, the window every app shares (`meokit::chooser` asks; docs/ui/ui-guide.md). It is a program
//! of its own, so that a fault here does not end the app that asked, and it runs as the signed-in user. The
//! list, the icons and the places are those of Files (crate::folder); nothing here changes a file except New
//! folder.
//!
//! `filechooser open|save <filter> <folder> <name> <window> [<formats> <format> <quality>]`: the folder to start in and the suggested name may
//! be "", and `window` is the asking one, over which this one stands. Where the display server refuses that,
//! nothing is asked and the answer is "cancelled": a chooser that stands alone could be hidden while the asker
//! goes on. The answer goes to the standard output (meokit::chooserproto); the end of the standard input means
//! that the asker is gone.
//!
//! `filechooser pick`: started by the system for a sandboxed app (include/filepick.h). The request says what to
//! list and which app asks; the window is made a trusted one over the asking window, and the answer is the chosen
//! file, opened here for reading, or for Save the path the user agreed to. The system ends the program when the
//! asker is gone.

use crate::files_rules::{self as rules, Kind};
use crate::folder::Folder;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::chooser::{self, Filter, Format, OUTER_H, OUTER_W};
use meokit::chooserproto as proto;
use meokit::gfx::{font_height, text_width, Font};
use meokit::process::{self, PipeReader};
use meokit::ui::{self, key, theme, Icon, TableEvent, Ui};
use meokit::{fs, settings, sys, win};

/// The window takes no click and no key this long after it opened: what was meant for the window under it
/// must press nothing here.
const DEAF_MS: u32 = 300;
/// The asker is looked for this often.
const LOOK_MS: u32 = 250;
/// The strip at the bottom: the line over it and the buttons.
const FOOTER_H: i32 = 36;
const FOOTER_PAD: i32 = 8;
const FILTER_W: i32 = 128;
/// The strip of a Save as with formats: two rows with this between them, their labels in a column.
const FOOTER_TWO_H: i32 = 64;
const ROWS_GAP: i32 = 8;
const LABEL_W: i32 = 48;
const LABEL_SPACE: i32 = 8;
const SLIDER_TRACK_W: i32 = 136;

#[derive(Clone, PartialEq)]
enum Modal {
    None,
    /// The name is taken: replace the file at this path?
    Replace(String),
    /// What could not be done, and why.
    Error(&'static str, String),
    NewFolder,
}

struct Chooser {
    folder: Folder,
    save: bool,
    /// What was asked for, and whether "All files" was chosen instead.
    asked: Filter,
    all: usize,
    /// The name field (Save as).
    name: String,
    /// What the New folder prompt holds.
    input: String,
    modal: Modal,
    /// Put the keyboard into the name field at the next frame.
    focus_name: bool,
    opened: u32,
    /// The asking program's pipe; `None` when the system asked for a sandboxed app.
    asker: Option<PipeReader>,
    /// What the title bar says.
    title: String,
    /// The chosen path; `None` until one is, which also means cancelled.
    answer: Option<String>,
    /// The kinds of file Save as offers (none for a plain one), the chosen one and the quality.
    formats: Vec<Format<'static>>,
    format: usize,
    quality: i32,
    /// Did the list use Enter in this frame? Then it does not save as well.
    listed: bool,
}

fn text_files(name: &str) -> bool {
    rules::kind(name) == Kind::Text
}

fn pictures(name: &str) -> bool {
    rules::kind(name) == Kind::Picture
}

/// What a filter lists, its name in the list of filters and what an empty folder says under it.
fn filter_of(filter: Filter) -> (Option<fn(&str) -> bool>, &'static str, &'static str) {
    match filter {
        Filter::All => (None, "All files", "This folder is empty"),
        Filter::Text => (Some(text_files), "Text files", "No text files here"),
        Filter::Pictures => (Some(pictures), "Pictures", "No pictures here"),
        Filter::Only(name, _) => (None, name, "No files of this kind here"),
    }
}

/// Does `path` pass through a name that two entries of a folder show? A name that is not UTF-8 is listed with
/// U+FFFD in place of the bad bytes, so it can read the same as the real name of another file.
fn shown_twice(path: &str) -> bool {
    path.match_indices('/').any(|(at, _)| {
        let name = path[at + 1..].split('/').next().unwrap_or("");
        let parent = if at == 0 { "/" } else { &path[..at] };
        name.contains(char::REPLACEMENT_CHARACTER)
            && fs::read_dir(parent).is_ok_and(|list| list.iter().filter(|e| e.name == name).count() > 1)
    })
}

/// `text` cut to whole characters with "..." so that it fits `room` pixels of a title bar.
fn fitted(mut text: String, room: i32) -> String {
    if text_width(Font::SemiBold, &text) <= room {
        return text;
    }
    while !text.is_empty() && text_width(Font::SemiBold, &text) + text_width(Font::SemiBold, "...") > room {
        text.pop();
    }
    text + "..."
}

/// The room for the title of the smallest window: its width without the buttons and as much on the other side.
const TITLE_ROOM: i32 = OUTER_W - 2 * 58;

const SHOWN_TWICE: &str = "Two items share this name. Rename one first.";

impl Chooser {
    fn filter(&mut self) {
        let shown = if self.all == 1 { Filter::All } else { self.asked };
        (self.folder.keep, _, self.folder.empty_text) = filter_of(shown);
        self.folder.endings = match shown {
            Filter::Only(_, endings) => Some(endings),
            _ => None,
        };
    }

    fn done(&mut self, ui: &mut Ui, path: String) {
        self.answer = Some(path);
        ui.close();
    }

    /// The item was double-clicked, or Enter or the button was pressed on it.
    fn open(&mut self, ui: &mut Ui) {
        let Some(entry) = self.folder.selected_entry() else { return };
        let (name, is_dir) = (entry.name.clone(), entry.is_dir);
        let path = fs::join(&self.folder.dir, &name);
        if shown_twice(&path) {
            self.modal = Modal::Error("Cannot open", String::from(SHOWN_TWICE));
        } else if is_dir {
            self.folder.navigate(&path);
        } else if self.save {
            self.name = name;
            self.follow_name();
            self.save_as(ui);
        } else if self.asker.is_none() {
            self.hand_over(ui, path);
        } else if path.len() > proto::MAX_PATH {
            self.modal = Modal::Error("Cannot open", String::from("The path is too long"));
        } else {
            self.done(ui, path);
        }
    }

    /// Give a sandboxed app the file: opened here, so that it gets the file that was on the screen.
    fn hand_over(&mut self, ui: &mut Ui, path: String) {
        match chooser::pick_open(&path) {
            Ok(Some(file)) if chooser::pick_answer(Some(&file)) => self.done(ui, path),
            Ok(Some(_)) => self.modal = Modal::Error("Cannot open", String::from("This file cannot be given to an app")),
            Ok(None) => self.modal = Modal::Error("Cannot open", String::from("Only a plain file, not a link, can be given to an app.")),
            Err(e) => self.modal = Modal::Error("Cannot open", e.explain("open", &path)),
        }
    }

    /// A name with the ending of one of the formats chooses that format.
    fn follow_name(&mut self) {
        if let Some((format, _)) = proto::ending_of(&self.name, &self.formats) {
            self.format = format;
        }
    }

    /// Save under the name in the field: a folder of that name is entered, a file is asked about.
    fn save_as(&mut self, ui: &mut Ui) {
        // the folder of that name is entered as typed; a file gets the ending of its format
        let typed_folder = !self.name.is_empty() && fs::stat(&fs::join(&self.folder.dir, &self.name)).is_ok_and(|s| s.1);
        if !typed_folder {
            self.name = proto::final_name(&self.name, &self.formats, self.format);
        }
        if let Err(m) = rules::check_name(&self.folder.dir, &self.name, fs::NAME_MAX, fs::PATH_MAX) {
            self.modal = Modal::Error("Cannot save", m);
            return;
        }
        let path = fs::join(&self.folder.dir, &self.name);
        if shown_twice(&path) {
            self.modal = Modal::Error("Cannot save", String::from(SHOWN_TWICE));
            return;
        }
        match fs::stat(&path) {
            Ok((_, true)) => {
                self.folder.navigate(&path);
                self.name.clear();
            }
            Ok(_) => self.modal = Modal::Replace(path),
            Err(e) if e == fs::Error::NOT_FOUND => self.write_to(ui, path, false),
            Err(e) => self.modal = Modal::Error("Cannot save", e.explain("save", &path)),
        }
    }

    /// Answer with `path` if a file can be made there. The probe is the temporary file a save begins with,
    /// removed again at once; an existing file is not touched.
    /// `replace`: the user was asked about the file at `path`.
    fn write_to(&mut self, ui: &mut Ui, path: String, replace: bool) {
        match fs::Replacement::new(&path) {
            Ok(_) if self.asker.is_none() => match chooser::pick_answer_save(&path, replace) {
                Ok(true) => self.done(ui, path),
                Ok(false) => self.modal = Modal::Error("Cannot save", String::from("An app cannot save over this.")),
                Err(e) => self.modal = Modal::Error("Cannot save", e.explain("save", &path)),
            },
            Ok(_) => self.done(ui, path),
            Err(e) => self.modal = Modal::Error("Cannot save", e.explain("save", &path)),
        }
    }

    fn new_folder(&mut self) {
        let dir = self.folder.dir.clone();
        if let Err(m) = rules::check_name(&dir, &self.input, fs::NAME_MAX, fs::PATH_MAX) {
            self.modal = Modal::Error("Cannot make the folder", m);
            return;
        }
        let path = fs::join(&dir, &self.input);
        match fs::create_dir(&path) {
            Ok(()) => {
                self.folder.navigate(&path);
                self.modal = Modal::None;
                self.focus_name = true;
            }
            Err(e) => self.modal = Modal::Error("Cannot make the folder", e.explain("create", &path)),
        }
    }

    fn toolbar(&mut self, ui: &mut Ui) {
        ui.toolbar(|ui| {
            // Save as has New folder where Open has the search; then the two views
            let buttons = if self.save { 3 } else { 2 };
            let tail = buttons * theme::ICON_BTN_W + 3 * theme::ROW_GAP;
            // 104 px: the search of this window is narrower than that of Files
            if self.folder.nav_bar(ui, tail, (!self.save).then_some(104)) {
                self.folder.reload();
            }
            if self.save && ui.icon_button(Icon::NewFolder, true) {
                self.input.clear();
                self.modal = Modal::NewFolder;
            }
            self.folder.view_buttons(ui);
        });
    }

    fn browser(&mut self, ui: &mut Ui) {
        let sidebar = self.folder.sidebar_rows(&[], &[], &[]);
        let mut place = sidebar.here;
        let mut place_chosen = false;
        ui.columns(
            theme::FILES_SIDEBAR_W + theme::BORDER,
            |ui| place_chosen = ui.sidebar_tiles(&sidebar.tiles(), &mut place),
            |ui| {
                if self.folder.focus_table {
                    self.folder.focus_table = false;
                    ui.autofocus();
                }
                // in Save as the files are there to be seen, not to be taken
                let faded: Vec<bool> = self.folder.entries.iter().map(|e| rules::is_hidden(&e.name) || (self.save && !e.is_dir)).collect();
                let event = if self.folder.shows_icons() { self.folder.icons(ui, &faded, None, None).event } else { self.folder.list(ui, &faded) };
                match self.folder.handle(event, ui.now) {
                    TableEvent::Select(_) if self.save => {
                        if let Some(e) = self.folder.selected_entry().filter(|e| !e.is_dir) {
                            self.name = e.name.clone();
                            self.follow_name();
                        }
                    }
                    TableEvent::Open(_) => {
                        self.listed = true;
                        self.open(ui);
                    }
                    _ => {}
                }
            },
        );
        if place_chosen {
            self.folder.choose(&sidebar, place);
        }
    }

    /// Save as with a choice of format: the name on its own row; format, quality and the buttons below.
    fn footer_formats(&mut self, ui: &mut Ui) {
        let top = ui.place(0, 0).y;
        let w = ui.width_available();
        ui.canvas().fill(0, top, w, theme::BORDER, theme::line());
        let height = 2 * theme::CTRL_H + ROWS_GAP;
        let row = |n: i32| meokit::ui::Rect {
            x: FOOTER_PAD,
            y: top + theme::BORDER + (FOOTER_TWO_H - height) / 2 + n * (theme::CTRL_H + ROWS_GAP),
            w: w - 2 * FOOTER_PAD,
            h: theme::CTRL_H,
        };
        let label = |ui: &mut Ui, text: &str| {
            let at = ui.place(LABEL_W + LABEL_SPACE - theme::ROW_GAP, theme::CTRL_H);
            let y = at.y + (at.h - font_height(Font::Body)) / 2;
            ui.canvas().text(Font::Body, at.x, y, text, theme::fg());
        };
        let (mut enter, mut cancelled) = (false, false);
        ui.region(row(0), |ui| {
            ui.row(|ui| {
                label(ui, "Name");
                if self.focus_name {
                    self.focus_name = false;
                    ui.autofocus();
                }
                let field = row(0).w - LABEL_W - LABEL_SPACE;
                let (changed, submitted) = ui.text_input_w(&mut self.name, field);
                if changed {
                    self.follow_name();
                }
                enter |= submitted;
            });
        });
        ui.region(row(1), |ui| {
            ui.row(|ui| {
                label(ui, "Format");
                let formats = self.formats.clone();
                let names: Vec<&str> = formats.iter().map(|f| f.label).collect();
                if ui.segmented(&names, &mut self.format) {
                    self.name = proto::with_format(&self.name, &self.formats, self.format);
                }
                if self.formats[self.format].quality {
                    ui.place(12 - 2 * theme::ROW_GAP, 0);
                    let text_w = text_width(Font::Body, "Quality") + 8 - theme::ROW_GAP;
                    let at = ui.place(text_w, theme::CTRL_H);
                    let y = at.y + (at.h - font_height(Font::Body)) / 2;
                    ui.canvas().text(Font::Body, at.x, y, "Quality", theme::fg());
                    let slider = ui.place(ui.slider_width(SLIDER_TRACK_W), theme::CTRL_H);
                    ui.region(slider, |ui| {
                        ui.row(|ui| {
                            ui.slider(&mut self.quality);
                        });
                    });
                    self.quality = self.quality.max(1);
                }
                ui.push_right(ui.button_width("Cancel") + theme::ROW_GAP + ui.button_width("Save"));
                if ui.button("Cancel") {
                    ui.close();
                    cancelled = true;
                }
                if ui.primary_button_enabled("Save", !self.name.is_empty()) {
                    enter = true;
                }
            });
        });
        // Enter saves from the format and the slider too, not from the list, a question or Cancel
        enter |= matches!(ui.key_pressed(), Some(k) if k.code == key::ENTER && k.mods == 0) && !self.listed;
        if enter && !cancelled && self.modal == Modal::None && !self.name.is_empty() {
            self.save_as(ui);
        }
    }

    /// The strip at the bottom: the filter or the name, then Cancel and Open or Save.
    fn footer(&mut self, ui: &mut Ui) {
        let top = ui.place(0, 0).y;
        let w = ui.width_available();
        ui.canvas().fill(0, top, w, theme::BORDER, theme::line());
        let inner = meokit::ui::Rect {
            x: FOOTER_PAD,
            // the odd pixel goes above, as drawn
            y: top + theme::BORDER + (FOOTER_H - theme::CTRL_H) / 2,
            w: w - 2 * FOOTER_PAD,
            h: theme::CTRL_H,
        };
        ui.region(inner, |ui| {
            ui.row(|ui| {
                let ok = if self.save { "Save" } else { "Open" };
                let buttons = ui.button_width("Cancel") + theme::ROW_GAP + ui.button_width(ok);
                let ready = if self.save {
                    let label_w = text_width(Font::Body, "Name") + 4;
                    let at = ui.place(label_w, theme::CTRL_H);
                    let y = at.y + (at.h - font_height(Font::Body)) / 2;
                    ui.canvas().text(Font::Body, at.x, y, "Name", theme::fg());
                    if self.focus_name {
                        self.focus_name = false;
                        ui.autofocus();
                    }
                    // what is left of the row, with 12 px between the field and Cancel
                    let field = inner.w - label_w - theme::ROW_GAP - 12 - buttons;
                    let (_, enter) = ui.text_input_w(&mut self.name, field);
                    ui.place(4, 0);
                    if enter && self.modal == Modal::None {
                        self.save_as(ui);
                    }
                    !self.name.is_empty()
                } else {
                    let both = [filter_of(self.asked).1, "All files"];
                    let names = if self.asked == Filter::All { &both[1..] } else { &both[..] };
                    if ui.dropdown_w(names, &mut self.all, FILTER_W) {
                        self.filter();
                        self.folder.reload();
                    }
                    ui.push_right(buttons);
                    self.folder.selected_entry().is_some()
                };
                if ui.button("Cancel") {
                    ui.close();
                }
                if ui.primary_button_enabled(ok, ready) {
                    if self.save {
                        self.save_as(ui);
                    } else {
                        self.open(ui);
                    }
                }
            });
        });
    }

    fn dialogs(&mut self, ui: &mut Ui) {
        match self.modal.clone() {
            Modal::None => {}
            Modal::Replace(path) => {
                let title = format!("Replace {}?", rules::drawn(fs::file_name(&path)));
                // Cancel is the first button and has the focus
                match ui.dialog_danger(&title, "The old file will be lost.", &["Cancel", "Replace"]) {
                    Some(1) => {
                        self.modal = Modal::None;
                        self.write_to(ui, path, true);
                    }
                    Some(_) => {
                        self.modal = Modal::None;
                        self.focus_name = true;
                    }
                    None => {}
                }
            }
            Modal::Error(title, message) => {
                if ui.dialog(title, &message, &["OK"]).is_some() {
                    self.modal = Modal::None;
                }
            }
            Modal::NewFolder => match ui.prompt("New folder", "Name", &mut self.input, "Create") {
                Some(true) => self.new_folder(),
                Some(false) => self.modal = Modal::None,
                None => {}
            },
        }
    }

    fn frame(&mut self, ui: &mut Ui) {
        if sys::now_ms().wrapping_sub(self.opened) < DEAF_MS {
            ui.ignore_input();
        }
        // the asker writes nothing: its pipe ends when it is gone, and then nobody waits for an answer
        if let Some(asker) = self.asker.as_mut() {
            let mut byte = [0u8; 1];
            match asker.read(&mut byte) {
                Err(e) if e.would_block() => ui.request_frame_in(LOOK_MS),
                Ok(n) if n > 0 => ui.request_frame_in(LOOK_MS),
                _ => ui.close(),
            }
        }
        if settings::version() != self.folder.settings_seen && self.folder.read_view() {
            self.folder.reload();
        }
        if self.modal == Modal::None && matches!(ui.key_pressed(), Some(k) if k.code == key::ESC) {
            ui.close();
        }
        // no menus: the name is what its questions have on their title bar
        ui.menubar(&self.title, &[]);
        ui.edge_to_edge();
        self.toolbar(ui);
        // no formats or one: the window as it always was
        let two = self.save && self.formats.len() > 1;
        ui.reserve_bottom(if two { FOOTER_TWO_H } else { FOOTER_H });
        self.listed = false;
        self.browser(ui);
        match two {
            true => self.footer_formats(ui),
            false => self.footer(ui),
        }
        // a folder that could not be read: this window has no status bar to say so
        if self.folder.status_err && self.modal == Modal::None {
            let message = core::mem::take(&mut self.folder.status);
            self.folder.status_err = false;
            self.modal = Modal::Error("Cannot open", message);
            ui.request_frame();
        }
        self.dialogs(ui);
    }
}

pub fn main(args: Vec<String>) {
    let arg = |i: usize| args.get(i).map(String::as_str).unwrap_or("");
    let picking = arg(1) == "pick";
    // started by the system there is no asking program, and descriptor 0 is not this program's to close
    let mut pipes = (!picking).then(process::stdio);
    let request = if picking { chooser::pick_request() } else { None };
    if (picking && request.is_none()) || pipes.as_mut().is_some_and(|p| p.0.set_nonblocking(true).is_err()) {
        return;
    }
    let save = match &request {
        Some((_, _, suggested)) => suggested.is_some(),
        None => arg(1) == "save",
    };
    let (asker, mut to_asker) = pipes.unzip();
    let title = match &request {
        Some((_, app, _)) => fitted(format!("{} for {}", if save { "Save" } else { "Open" }, app), TITLE_ROOM),
        None => String::from(if save { "Save as" } else { "Open" }),
    };
    let mut c = Chooser {
        folder: Folder::new(None),
        save,
        // kept for as long as the program runs, which is one question
        asked: match &request {
            Some((filter, _, _)) => *filter,
            None => Filter::from_word(String::from(arg(2)).leak()),
        },
        all: 0,
        name: request.as_ref().and_then(|r| r.2.clone()).unwrap_or_else(|| String::from(arg(4))),
        input: String::new(),
        modal: Modal::None,
        focus_name: save,
        opened: 0,
        asker,
        title: title.clone(),
        answer: None,
        formats: proto::formats_from_word(String::from(arg(6)).leak()),
        format: 0,
        quality: i32::from(proto::clamp_quality(arg(8).parse().unwrap_or(100))),
        listed: false,
    };
    c.format = arg(7).parse().unwrap_or(0).min(c.formats.len().saturating_sub(1));
    c.folder.focus_table = !save;
    c.folder.read_view();
    c.filter();
    let documents = fs::join(&c.folder.home, "Documents");
    let start = match arg(3) {
        "" if fs::stat(&documents).map(|s| s.1).unwrap_or(false) => documents,
        "" => c.folder.home.clone(),
        folder => String::from(folder),
    };
    c.folder.start(&start);

    let opts = win::Opts {
        title: &title,
        pos: None,
        size: (OUTER_W, OUTER_H - theme::TITLE_H),
        flags: win::NO_CHIP,
    };
    if let Some(window) = win::create(&opts) {
        let stands = match picking {
            true => chooser::pick_attach(window),
            false => arg(5).parse().is_ok_and(|base| win::set_over(window, base)),
        };
        if stands {
            c.opened = sys::now_ms();
            win::set_min_size(window, opts.size.0, opts.size.1);
            ui::attach(window, true, |ui| c.frame(ui));
        } else {
            win::close(window);
        }
    }
    if picking {
        if c.answer.is_none() {
            chooser::pick_answer(None);
        }
        return;
    }
    // an asker that is gone does not hear it
    let answer = match c.formats.is_empty() {
        true => proto::encode(c.answer.as_deref()),
        false => proto::encode_as(c.answer.as_deref(), c.format as u8, c.quality as u8),
    };
    if let Some(to_asker) = to_asker.as_mut() {
        let _ = to_asker.write_all(&answer);
    }
}
