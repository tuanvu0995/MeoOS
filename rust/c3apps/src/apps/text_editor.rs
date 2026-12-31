//! Editor: a plain-text editor. New / Open / Save / Save As (with the file chooser every app shares), undo
//! and redo, selection with mouse and keyboard, clipboard, find and replace, go to line, line numbers and word
//! wrap, and a prompt before unsaved changes are lost. The commands are in the window's menus.
//! Text is UTF-8; a file that is not valid UTF-8 can be viewed but is never overwritten silently.
use meokit::editor::{Editor, LineCommand};
use meokit::highlight::Language;
use crate::languages;
use crate::eol::Eol;
use crate::find::Query;
use meokit::chooser::{self, Answer, Chooser, Filter};
use meokit::fs;
use meokit::gfx::{font_height, text_width, Font};
use meokit::ui::{self, key, theme, CloseReason, Icon, Menu, Rect, Ui, FILL};
use alloc::format;
use alloc::rc::Rc;
use alloc::string::String;
use alloc::vec::Vec;

/// Largest file Editor opens.
const MAX_FILE: usize = 16 << 20;
/// Each line costs four bytes of index: this many are 16 MiB of it.
const MAX_LINES: usize = 4 << 20;
/// A file that is not UTF-8 is shown through a converted copy of up to three times its size.
const MAX_NOT_UTF8: usize = 4 << 20;
/// Matches are counted up to this many.
const COUNT_MAX: usize = 9999;
/// The selection, when it is one whole word.
fn selected_word(ed: &Editor) -> Option<&str> {
    let (a, b) = ed.selection();
    let part = |c: char| c.is_alphanumeric() || c == '_';
    let word = &ed.text[a..b];
    let alone = !ed.text[..a].chars().next_back().is_some_and(part) && !ed.text[b..].chars().next().is_some_and(part);
    (a < b && b - a <= 200 && alone && word.chars().all(part)).then_some(word)
}

/// Rows of the bars under the menus, and the width of what stands after the Replace field.
const BAR_ROW: i32 = 28;
const BAR_ROW_2: i32 = 24;
const BAR_PAD: i32 = 8;
const COUNT_W: i32 = 64;
const BAR_BTN_W: i32 = 24;
const REPLACE_W: i32 = 176;

mod print;
mod tabs;

/// What to do once unsaved changes have been saved or discarded.
#[derive(PartialEq, Clone, Copy)]
enum Then {
    Nothing,
    CloseTab,
    Close,
}

#[derive(PartialEq, Clone)]
enum Modal {
    None,
    /// The file to open is being chosen.
    Open,
    /// Where to save is being chosen.
    SaveAs(Then),
    Unsaved(Then),
}

/// The bar above the text.
#[derive(PartialEq, Clone, Copy)]
enum Bar {
    None,
    Find,
    Replace,
    GoToLine,
}

/// What the bars hold.
struct Search {
    bar: Bar,
    text: String,
    with: String,
    match_case: bool,
    whole_word: bool,
    /// Which match is selected, how many there are, and the selected bytes; `None` until looked for, and again
    /// when the text or the question changes.
    found: Option<(usize, usize, (usize, usize))>,
    line: String,
    /// Put the keyboard into the bar, or back into the text, at the next frame.
    focus_bar: bool,
    focus_text: bool,
}

struct Doc {
    /// The tabs that are not in front, in their order, and where the one in front stands among them.
    others: Vec<tabs::Tab>,
    at: usize,
    /// Files handed over by a later launch that are not open yet.
    pending: Vec<String>,
    ed: Editor,
    /// Absolute path, or empty for a document that was never saved.
    path: String,
    /// The file on disk is not valid UTF-8 (shown with replacement characters): Save asks for a new name.
    lossy: bool,
    /// How the file's lines end, found when it was loaded and kept when it is saved.
    eol: Eol,
    status: String,
    status_err: bool,
    modal: Modal,
    /// What the Open and Save as prompts hold.
    /// Error shown inside the open prompt.
    search: Search,
    /// The installed languages; looked at again when the window gets the focus.
    languages: Vec<Rc<Language>>,
    /// The list of languages is open, and whether the window had the focus in the last frame.
    picking: bool,
    had_focus: bool,
    /// The file chooser that is open, and whether it is for Save As.
    choosing: Option<(bool, Chooser)>,
}

impl Doc {
    fn ok(&mut self, m: String) {
        self.status = m;
        self.status_err = false;
    }
    fn query(&self) -> Option<Query> {
        Query::new(&self.search.text, self.search.match_case, self.search.whole_word)
    }

    /// Show a bar; a selection within one line is what Find starts with.
    fn open_bar(&mut self, bar: Bar) {
        if matches!(bar, Bar::Find | Bar::Replace) {
            let (a, b) = self.ed.selection();
            let chosen = &self.ed.text[a..b];
            if a < b && b - a <= 200 && !chosen.contains('\n') {
                self.search.text = String::from(chosen);
            }
            self.search.found = None;
        }
        self.search.line.clear();
        self.search.bar = bar;
        self.search.focus_bar = true;
    }

    fn close_bar(&mut self) {
        self.search.bar = Bar::None;
        self.search.focus_text = true;
    }

    /// Select the next match after the selection, or the one before it, going round at the ends.
    fn find(&mut self, forward: bool) {
        let Some(q) = self.query() else { return };
        let text = &self.ed.text;
        let (a, b) = self.ed.selection();
        let m = if forward { q.next(text, b).or_else(|| q.next(text, 0)) } else { q.previous(text, a).or_else(|| q.previous(text, text.len())) };
        let Some(m) = m else {
            self.search.found = Some((0, 0, (a, b)));
            return self.fail(String::from("Not found"));
        };
        // from the match shown before, the next one needs no counting
        let (index, total) = match self.search.found {
            Some((i, n, at)) if i > 0 && at == (a, b) && n < COUNT_MAX => (if forward { i % n + 1 } else { (i + n - 2) % n + 1 }, n),
            _ => q.tally(text, m.0, COUNT_MAX),
        };
        self.search.found = Some((index, total, m));
        self.ed.select(m.0, m.1);
        self.status.clear();
        self.status_err = false;
    }

    /// Replace the selected match and go on to the next one.
    fn replace_one(&mut self) {
        let Some(q) = self.query() else { return };
        let (a, b) = self.ed.selection();
        if q.is_match(&self.ed.text, a, b) {
            self.ed.replace_between(a, b, &self.search.with);
            self.search.found = None;
        }
        self.find(true);
    }

    /// Replace every match, as one step of undo.
    fn replace_all(&mut self) {
        let Some(q) = self.query() else { return };
        self.search.found = None;
        match q.replace_all(&self.ed.text, &self.search.with) {
            Some((a, b, new, n)) => {
                if self.ed.replace_between(a, b, &new) {
                    self.ok(format!("Replaced {}", n));
                } else if self.ed.read_only {
                    self.fail(String::from("Read only"));
                }
            }
            None if q.next(&self.ed.text, 0).is_some() => self.fail(String::from("Not enough memory for this change")),
            None => self.fail(String::from("Not found")),
        }
    }

    fn go_to_line(&mut self) {
        let lines = self.ed.line_count();
        match self.search.line.trim().parse::<usize>() {
            Ok(n) if n >= 1 && n <= lines => {
                self.ed.goto_line(n);
                self.status.clear();
                self.status_err = false;
                self.close_bar();
            }
            _ => self.fail(format!("Type a number from 1 to {}", lines)),
        }
    }

    /// The bar under the menus: find, replace or go to line.
    fn bar(&mut self, ui: &mut Ui) {
        let kind = self.search.bar;
        if kind == Bar::None {
            return;
        }
        let height = if kind == Bar::Replace { BAR_ROW + BAR_ROW_2 } else { BAR_ROW };
        let width = ui.width_available();
        let r = ui.place(width, height + theme::BORDER);
        ui.canvas().fill(r.x, r.y + height, r.w, theme::BORDER, theme::line());
        let row = |y: i32| Rect { x: r.x + BAR_PAD, y, w: r.w - 2 * BAR_PAD, h: theme::CTRL_H };
        let first = row(r.y + (BAR_ROW - theme::CTRL_H) / 2);
        let second = row(r.y + BAR_ROW);
        if kind == Bar::GoToLine {
            ui.region(first, |ui| {
                ui.row(|ui| {
                    if core::mem::take(&mut self.search.focus_bar) {
                        ui.autofocus();
                    }
                    let label = "Go to line";
                    let at = ui.place(text_width(Font::Small, label), theme::CTRL_H);
                    let y = at.y + (at.h - font_height(Font::Small)) / 2;
                    ui.canvas().text(Font::Small, at.x, y, label, theme::text2());
                    let field = first.w - at.w - BAR_BTN_W - 2 * theme::ROW_GAP;
                    if ui.text_input_w(&mut self.search.line, field).1 {
                        self.go_to_line();
                    }
                    if ui.icon_button_w(Icon::Close, BAR_BTN_W) {
                        self.close_bar();
                    }
                });
            });
            return;
        }
        // Tab follows the order of drawing: the two fields first, then the buttons of each row
        let find_w = first.w - COUNT_W - 5 * BAR_BTN_W - 6 * theme::ROW_GAP;
        let with_w = second.w - REPLACE_W - theme::ROW_GAP;
        ui.region(Rect { w: find_w, ..first }, |ui| {
            if core::mem::take(&mut self.search.focus_bar) {
                ui.autofocus();
            }
            let (changed, enter) = ui.text_input_w(&mut self.search.text, find_w);
            if changed {
                self.search.found = None;
            }
            let shift = matches!(ui.key_pressed(), Some(k) if k.mods & ui::MOD_SHIFT != 0);
            if enter {
                self.find(!shift);
            }
        });
        if kind == Bar::Replace {
            ui.region(Rect { w: with_w, ..second }, |ui| {
                if ui.text_input_w(&mut self.search.with, with_w).1 {
                    self.replace_one();
                }
            });
        }
        ui.region(Rect { x: first.x + find_w + theme::ROW_GAP, w: first.w - find_w - theme::ROW_GAP, ..first }, |ui| {
            ui.row(|ui| {
                let count = match self.search.found {
                    Some((i, n, _)) => format!("{} of {}", i, n),
                    None => String::new(),
                };
                let at = ui.place(COUNT_W, theme::CTRL_H);
                let x = at.x + (at.w - text_width(Font::Small, &count)) / 2;
                ui.canvas().text(Font::Small, x, at.y + (at.h - font_height(Font::Small)) / 2, &count, theme::text2());
                for (label, on) in [("Aa", &mut self.search.match_case), ("W", &mut self.search.whole_word)] {
                    if ui.button_w(label, BAR_BTN_W, *on, true) {
                        *on = !*on;
                        self.search.found = None;
                    }
                }
                if ui.icon_button_w(Icon::Parent, BAR_BTN_W) {
                    self.find(false);
                }
                if ui.icon_button_w(Icon::Down, BAR_BTN_W) {
                    self.find(true);
                }
                if ui.icon_button_w(Icon::Close, BAR_BTN_W) {
                    self.close_bar();
                }
            });
        });
        if kind == Bar::Replace {
            ui.region(Rect { x: second.x + with_w + theme::ROW_GAP, w: REPLACE_W, ..second }, |ui| {
                ui.row(|ui| {
                    let buttons = ui.button_width("Replace") + theme::ROW_GAP + ui.button_width("All");
                    ui.push_right(buttons);
                    if ui.button("Replace") {
                        self.replace_one();
                    }
                    if ui.button("All") {
                        self.replace_all();
                    }
                });
            });
        }
    }

    fn fail(&mut self, m: String) {
        self.status = m;
        self.status_err = true;
    }

    /// Turn what the user typed into an absolute path (relative names are taken from the folder of
    /// the current document).
    fn resolve(&self, typed: &str) -> String {
        let t = typed.trim();
        if t.starts_with('/') {
            String::from(t)
        } else {
            let base = if self.path.is_empty() { String::from("/") } else { fs::parent(&self.path) };
            fs::join(&base, t)
        }
    }

    /// Color by `language`, with line numbers when there is one.
    fn use_language(&mut self, language: Option<Rc<Language>>) {
        self.ed.line_numbers = language.is_some();
        self.ed.set_language(language);
    }

    /// The language the name of the file calls for.
    fn language_by_name(&mut self) {
        let language = languages::for_file(&self.languages, fs::file_name(&self.path));
        self.use_language(language);
    }

    /// The list of languages, above the status bar. A choice holds until another file is opened.
    fn pick_language(&mut self, ui: &mut Ui) {
        if !self.picking {
            return;
        }
        // "Plain text" first, a check mark on the one in use, then the way to install more
        let current = languages::shown_name(self.ed.language());
        let mark = |name: &str| format!("{}{}", if name == current { '+' } else { '=' }, name);
        let mut names = alloc::vec![mark("Plain text")];
        names.extend(self.languages.iter().map(|l| mark(&l.name)));
        names.extend([String::from("-"), String::from("Get languages...")]);
        let names: Vec<&str> = names.iter().map(String::as_str).collect();
        let Some(choice) = ui.popup_menu_above(i32::MAX, ui.status_bar_top(), &names) else { return };
        self.picking = false;
        ui.request_frame();
        if let Some(i) = choice {
            // past the languages stands the way to install more; the list is read again when this window gets
            // the focus back
            if i > self.languages.len() {
                if !meokit::sys::launch("software --languages") {
                    self.fail(String::from("Cannot open Software"));
                }
                return;
            }
            let language = i.checked_sub(1).and_then(|i| self.languages.get(i)).cloned();
            self.use_language(language);
        }
    }

    /// Load `path`. A path that does not exist yet starts an empty document with that name.
    fn load(&mut self, path: &str) -> Result<(), String> {
        let name = fs::file_name(path);
        let short = || format!("Not enough memory to open {}", name);
        // room to type in, so that the first edit does not copy the whole text
        let size = fs::followed_metadata(path).map_or(0, |m| (m.size as usize).min(MAX_FILE));
        match fs::read_with_room(path, MAX_FILE, size / 16 + (64 << 10)) {
            Ok(bytes) => {
                let n = bytes.len();
                if bytes.iter().filter(|&&b| b == b'\n').count() >= MAX_LINES {
                    return Err(format!("{} has too many lines", name));
                }
                // (text, line endings, shown with replacements)
                let (text, eol, lossy) = match String::from_utf8(bytes) {
                    Ok(text) => {
                        let eol = Eol::detect(&text);
                        (eol.to_editor(text), eol, false)
                    }
                    Err(e) if e.as_bytes().len() > MAX_NOT_UTF8 => return Err(format!("{} is not UTF-8 text", name)),
                    Err(e) => {
                        let text = String::from_utf8_lossy(e.as_bytes()).into_owned();
                        let eol = if Eol::detect(&text) == Eol::Lf { Eol::Lf } else { Eol::Mixed }; // shown as it is
                        (text, eol, true)
                    }
                };
                // the document that is open stays until the new one is known to fit
                let mut index = Editor::new();
                index.set_string(text);
                index.allow_carets();
                // saved again, the replacements would take the place of the bytes they stand for
                index.read_only = lossy;
                if !index.index_lines() {
                    return Err(short());
                }
                (index.wrap, index.colors) = (self.ed.wrap, self.ed.colors);
                self.search.found = None;
                self.ed = index;
                (self.eol, self.lossy, self.path) = (eol, lossy, String::from(path));
                self.language_by_name();
                if lossy {
                    self.fail(format!("{} is not UTF-8 text: read only. Save as makes a UTF-8 copy.", name));
                } else {
                    self.ok(format!("Opened {} ({} bytes)", path, n));
                }
                Ok(())
            }
            Err(e) if e == fs::Error::NOT_FOUND => {
                if !fs::stat(&fs::parent(path)).map(|s| s.1).unwrap_or(false) {
                    return Err(format!("The folder {} does not exist", fs::parent(path)));
                }
                self.ed.set_text("");
                self.ed.read_only = false;
                self.path = String::from(path);
                self.lossy = false;
                self.eol = Eol::Lf;
                self.language_by_name();
                self.ok(format!("New file {} (not saved yet)", path));
                Ok(())
            }
            Err(e) if e == fs::Error::TOO_BIG => Err(format!("{} is larger than {} MB", name, MAX_FILE >> 20)),
            Err(e) if e.0 == -12 => Err(short()),
            Err(e) => Err(e.explain("open", path)),
        }
    }

    fn write_to(&mut self, path: &str) -> bool {
        if path.len() >= fs::PATH_MAX || fs::file_name(path).len() >= fs::NAME_MAX {
            self.fail(String::from("Cannot save: the name is too long"));
            return false;
        }
        // never over the file itself: what is shown has lost bytes
        if self.lossy && self.holds(path) {
            self.fail(format!("Cannot save over {}: it is not UTF-8 text", fs::file_name(path)));
            return false;
        }
        // another tab of that file must not be able to write old text over this one later
        let other = self.other_holding(path);
        if other.is_some_and(|i| self.other_is_unsaved(i)) {
            self.fail(format!("{} is open in another tab", fs::file_name(path)));
            return false;
        }
        // the file keeps the line endings it came with
        let eol = self.eol;
        let saved = fs::Replacement::new(path).and_then(|mut out| {
            let n = eol.write_to(&self.ed.text, |piece| out.write(piece))?;
            out.commit()?;
            Ok(n)
        });
        match saved {
            Ok(n) => {
                if let Some(i) = other {
                    self.drop_other(i);
                }
                self.ed.dirty = false;
                self.ed.read_only = false;
                self.lossy = false;
                let renamed = self.path != path;
                self.path = String::from(path);
                if renamed {
                    self.language_by_name();
                }
                self.ok(format!("Saved {} ({} bytes)", path, n));
                true
            }
            Err(e) => {
                // The text stays, and stays unsaved. Refused: a file that may be written sits in a folder that
                // may not, else it is the file itself.
                let folder = e.is_denied() && fs::File::open(path, fs::Mode::Append).is_ok();
                self.fail(match (folder, e.is_denied()) {
                    (true, _) => e.explain("change", &fs::parent(path)),
                    (false, true) => e.explain("save", path),
                    _ => format!("Cannot save {}: {}", path, e.message()),
                });
                false
            }
        }
    }

    /// Save to the current file, or ask for a name. Returns true when the text is on disk.
    fn save(&mut self, then: Then) -> bool {
        if self.path.is_empty() || self.lossy {
            self.ask_save_as(then);
            false
        } else {
            let p = self.path.clone();
            self.write_to(&p)
        }
    }

    fn ask_save_as(&mut self, then: Then) {
        self.modal = Modal::SaveAs(then);
    }

    fn ask_open(&mut self) {
        self.modal = Modal::Open;
    }

    /// Show the file chooser if it is not open, and act on its answer once there is one. `save` holds what to
    /// do after saving; `None` is Open.
    fn choose(&mut self, ui: &mut Ui, save: Option<Then>) {
        if self.choosing.as_ref().map(|c| c.0) != Some(save.is_some()) {
            self.choosing = None;
            // "" leaves the choice of the first folder to the chooser
            let folder = if self.path.is_empty() { String::new() } else { fs::parent(&self.path) };
            let started = if save.is_some() {
                let name = match fs::file_name(&self.path) {
                    "" => String::from("untitled.txt"),
                    name if self.lossy => format!("{}.utf8.txt", name),
                    name => String::from(name),
                };
                chooser::choose_save(ui, Filter::Text, &name, &folder)
            } else {
                chooser::choose_open(ui, Filter::Text, &folder)
            };
            match started {
                Ok(c) => self.choosing = Some((save.is_some(), c)),
                Err(_) => {
                    self.modal = Modal::None;
                    self.fail(String::from("Cannot show the file chooser"));
                    ui.request_frame();
                    return;
                }
            }
        }
        let Some(answer) = self.choosing.as_mut().and_then(|c| c.1.poll(ui)) else { return };
        self.choosing = None;
        self.modal = Modal::None;
        ui.request_frame();
        let Answer::Chosen(choice) = answer else { return };
        match save {
            None => self.open(choice.path()),
            Some(then) => {
                if self.write_to(choice.path()) {
                    self.proceed(then, ui);
                }
            }
        }
    }

    /// `open_tab`, with a failure shown in the status bar.
    fn open(&mut self, path: &str) {
        if let Err(m) = self.open_tab(path) {
            self.fail(m);
        }
    }

    /// Start an action that loses the document in front, asking first if it has unsaved changes.
    fn guarded(&mut self, then: Then, ui: &mut Ui) {
        if self.ed.dirty {
            self.modal = Modal::Unsaved(then);
        } else {
            self.proceed(then, ui);
        }
    }

    fn proceed(&mut self, then: Then, ui: &mut Ui) {
        self.modal = Modal::None;
        match then {
            Then::Nothing => {}
            Then::CloseTab => {
                if !self.close_tab() {
                    ui.close();
                }
                ui.request_frame();
            }
            // the window closes once every tab is saved or given up: each is asked about in front
            Then::Close if self.ed.dirty => self.modal = Modal::Unsaved(Then::Close),
            Then::Close => match self.unsaved_behind() {
                Some(i) => {
                    self.switch(i);
                    self.modal = Modal::Unsaved(Then::Close);
                    ui.request_frame();
                }
                None => ui.close(),
            },
        }
    }
}

/// The files a drop may bring: those that Files opens here, which are the ones no other app is for.
fn takes(name: &str) -> bool {
    crate::assoc::app_for(name).is_some_and(|a| a.program == crate::assoc_rules::EDITOR.program)
}

pub fn main(args: Vec<String>) {
    let mut d = Doc { others: Vec::new(), at: 0, pending: Vec::new(), ed: Editor::new(), path: String::new(), lossy: false, eol: Eol::Lf, status: String::new(), status_err: false, modal: Modal::None, languages: languages::installed(), picking: false, had_focus: false, search: Search { bar: Bar::None, text: String::new(), with: String::new(), match_case: false, whole_word: false, found: None, line: String::new(), focus_bar: false, focus_text: false },
        choosing: None };
    d.ed.line_numbers = false;
    d.ed.allow_carets();
    for p in args.iter().skip(1).filter(|p| !p.is_empty()) {
        // a relative name is meant from the folder of whoever started the editor
        let p = match fs::current_dir() {
            Some(dir) if !p.starts_with('/') => fs::join(&dir, p),
            _ => d.resolve(p),
        };
        d.pending.push(p);
    }
    d.open_pending();
    let mut last_title = String::new();

    // the content of the design's 584 x 372 reference window
    ui::run("Editor", 584, 346, |ui: &mut Ui| {
        ui.intercept_close(true);
        // what a later launch brought waits while a question or the chooser is up
        d.pending.extend(ui.open_requested_paths());
        d.open_pending();
        // the file name alone, the app's name for a new document; " *" marks unsaved changes
        let title = format!("{}{}", if d.path.is_empty() { "Editor" } else { fs::file_name(&d.path) }, if d.ed.dirty { " *" } else { "" });
        if title != last_title {
            ui.set_title(&title);
            last_title = title;
        }
        ui.menubar(
            "Editor",
            &[
                Menu::new("File")
                    .item_hint("New", "Ctrl+N")
                    .item_hint("Open", "Ctrl+O")
                    .item_hint("Save", "Ctrl+S")
                    .item_hint("Save as", "Ctrl+Shift+S")
                    .item_hint("Print...", "Ctrl+P")
                    .sep()
                    .item_hint("Close", "Ctrl+W"),
                Menu::new("Edit")
                    .item_hint("Undo", "Ctrl+Z")
                    .item_hint("Redo", "Ctrl+Shift+Z")
                    .sep()
                    .item_hint("Cut", "Ctrl+X")
                    .item_hint("Copy", "Ctrl+C")
                    .item_hint("Paste", "Ctrl+V")
                    .item_hint("Select all", "Ctrl+A")
                    .sep()
                    .item_hint("Find", "Ctrl+F")
                    .item_hint("Find next", "F3")
                    .item_hint("Find previous", "Shift+F3")
                    .item_hint("Replace", "Ctrl+H")
                    .item_hint("Go to line", "Ctrl+G"),
                Menu::new("Code")
                    .item_hint("Select next match", "Ctrl+D")
                    .item_hint("Select all matches", "Ctrl+Shift+L")
                    .item_hint("Add caret above", "Ctrl+Alt+Up")
                    .item_hint("Add caret below", "Ctrl+Alt+Down")
                    .sep()
                    .item_hint("Move line up", "Alt+Up")
                    .item_hint("Move line down", "Alt+Down")
                    .item_hint("Duplicate line", "Ctrl+Shift+D")
                    .item_hint("Delete line", "Ctrl+Shift+K")
                    .sep()
                    .item_hint("Indent", "Tab")
                    .item_hint("Outdent", "Shift+Tab")
                    .item_hint("Comment", "Ctrl+/"),
                Menu::new("View")
                    .check("Line numbers", "", d.ed.line_numbers)
                    .check("Syntax colours", "", d.ed.colors)
                    .check("Word wrap", "Alt+Z", d.ed.wrap)
                    .sep()
                    .item_hint("Next tab", "Ctrl+PgDn")
                    .enabled(d.count() > 1)
                    .item_hint("Previous tab", "Ctrl+PgUp")
                    .enabled(d.count() > 1)
                    .sep()
                    .item_hint("Language...", ""),
            ],
        );
        // the editor handles its own keys (undo, the clipboard, Select All); these are Editor's
        let keys = !ui.modal_open();
        let pressed = ui.key_pressed().filter(|_| keys);
        let shift = pressed.is_some_and(|k| k.mods & ui::MOD_SHIFT != 0);
        let ctrl = |letter: char| pressed.is_some_and(|k| k.mods & ui::MOD_CTRL != 0 && k.code == letter as u32);
        let f3 = pressed.is_some_and(|k| k.code == key::F1 + 2);
        let do_new = ctrl('n') || ui.menu_item("File/New");
        let do_open = ctrl('o') || ui.menu_item("File/Open");
        let do_save = (ctrl('s') && !shift) || ui.menu_item("File/Save");
        let do_save_as = (ctrl('s') && shift) || ui.menu_item("File/Save as");
        let do_close_tab = ctrl('w') || ui.menu_item("File/Close");
        let do_print = ctrl('p') || ui.menu_item("File/Print...");
        let page = |code: u32| pressed.is_some_and(|k| k.mods & ui::MOD_CTRL != 0 && k.code == code);
        let next_tab = page(key::PGDN) || ui.menu_item("View/Next tab");
        if (next_tab || page(key::PGUP) || ui.menu_item("View/Previous tab")) && d.modal == Modal::None {
            d.step_tab(next_tab);
        }
        if ui.menu_item("Edit/Undo") {
            d.ed.undo();
        }
        if ui.menu_item("Edit/Redo") {
            d.ed.redo();
        }
        if ui.menu_item("Edit/Cut") {
            d.ed.cut();
        }
        if ui.menu_item("Edit/Copy") {
            d.ed.copy();
        }
        if ui.menu_item("Edit/Paste") {
            d.ed.paste();
        }
        if ui.menu_item("Edit/Select all") {
            d.ed.select_all();
        }
        if ui.menu_item("Code/Select next match") {
            d.ed.add_next_match();
        }
        if ui.menu_item("Code/Select all matches") {
            d.ed.select_all_matches();
        }
        if ui.menu_item("Code/Add caret above") {
            d.ed.add_caret_vertical(false);
        }
        if ui.menu_item("Code/Add caret below") {
            d.ed.add_caret_vertical(true);
        }
        let commands = [
            ("Code/Move line up", LineCommand::MoveUp),
            ("Code/Move line down", LineCommand::MoveDown),
            ("Code/Duplicate line", LineCommand::Duplicate),
            ("Code/Delete line", LineCommand::Delete),
            ("Code/Indent", LineCommand::Indent),
            ("Code/Outdent", LineCommand::Unindent),
        ];
        if ui.menu_item("Code/Comment") && d.ed.toggle_comment() {
            d.search.found = None;
        }
        if ui.menu_item("View/Language...") {
            // the list the status bar opens
            d.picking = true;
            ui.request_frame();
        }
        if ui.menu_item("View/Syntax colours") {
            d.ed.colors = !d.ed.colors;
        }
        if ui.focused && !d.had_focus {
            // a language may have been installed or removed meanwhile
            d.languages = languages::installed();
        }
        d.had_focus = ui.focused;
        for (item, command) in commands {
            if ui.menu_item(item) && d.ed.line_command(command) {
                d.search.found = None;
            }
        }
        if ctrl('f') || ui.menu_item("Edit/Find") {
            d.open_bar(Bar::Find);
        }
        if ctrl('h') || ui.menu_item("Edit/Replace") {
            d.open_bar(Bar::Replace);
        }
        if ctrl('g') || ui.menu_item("Edit/Go to line") {
            d.open_bar(Bar::GoToLine);
        }
        let next = (f3 && !shift) || ui.menu_item("Edit/Find next");
        let previous = (f3 && shift) || ui.menu_item("Edit/Find previous");
        if next || previous {
            if d.search.text.is_empty() {
                d.open_bar(Bar::Find);
            } else {
                d.find(next);
            }
        }
        if ui.menu_item("View/Line numbers") {
            d.ed.line_numbers = !d.ed.line_numbers;
        }
        if ui.menu_item("View/Word wrap") {
            d.ed.wrap = !d.ed.wrap;
        }
        if d.search.bar != Bar::None && pressed.is_some_and(|k| k.code == key::ESC) {
            d.close_bar();
        }

        ui.edge_to_edge();
        d.tab_bar(ui);
        let had_bar = d.search.bar != Bar::None;
        d.bar(ui);
        ui.reserve_bottom(theme::STATUS_BAR_H);
        if had_bar && d.search.bar == Bar::None {
            // the bar was drawn and then closed: the text area gets its number, and the keyboard, in the next frame
            ui.request_frame();
        } else if d.modal == Modal::None && (core::mem::take(&mut d.search.focus_text) || (d.search.bar == Bar::None && !ui.has_focus())) {
            ui.autofocus();
        }
        // the other places where what is searched for stands; without a search, the selected word
        let finding = matches!(d.search.bar, Bar::Find | Bar::Replace);
        if finding {
            d.ed.mark = (!d.search.text.is_empty()).then(|| d.search.text.clone());
            (d.ed.mark_case, d.ed.mark_whole) = (d.search.match_case, d.search.whole_word);
        } else {
            d.ed.mark = selected_word(&d.ed).map(String::from);
            (d.ed.mark_case, d.ed.mark_whole) = (true, true);
        }
        d.ed.mark_quiet = true;
        // lit also with selections, with a menu open and while a line number is typed
        d.ed.lit_line = Some(!finding);
        let caret_before = d.ed.cursor;
        let edited = ui.text_area(&mut d.ed, FILL);
        if edited {
            d.search.found = None;
        }
        if edited || d.ed.cursor != caret_before {
            // a message stays until the user goes on working; then the position shows again
            d.status.clear();
            d.status_err = false;
        }
        if d.ed.take_carets_full() {
            d.fail(String::from("No more than 10,000 carets"));
        }
        if d.ed.take_short_of_memory() {
            d.fail(String::from("Not enough memory for this change"));
        }
        if let Some(n) = meokit::editor::take_copy_refused() {
            let why = if n > 1 << 20 { "the clipboard holds 1 MB at most" } else { "the clipboard did not take it" };
            d.fail(format!("Cannot copy: {}", why));
        }

        if do_new && d.modal == Modal::None && d.new_tab() {
            ui.request_frame();
        }
        if do_open && d.modal == Modal::None {
            d.ask_open();
            ui.request_frame();
        }
        if do_close_tab && d.modal == Modal::None {
            d.guarded(Then::CloseTab, ui);
        }
        if do_save {
            d.save(Then::Nothing);
        }
        if do_save_as {
            d.ask_save_as(Then::Nothing);
        }

        // status bar: a message if there is one, otherwise the position; language, encoding and line
        // ending at the right
        let (l, c) = d.ed.line_col();
        let left = match (d.status.is_empty(), d.ed.caret_count()) {
            (false, _) => d.status.clone(),
            (true, 1) => format!("Ln {}, Col {}", l, c),
            (true, n) => format!("{} selections", n),
        };
        let right = format!("{} {}", if d.lossy { "Not UTF-8" } else { "UTF-8" }, d.eol.name());
        if ui.status_bar_choice(&left, &languages::shown_name(d.ed.language()), &right, d.status_err) {
            d.picking = true;
            ui.request_frame();
        }

        // files dropped anywhere on the window open in tabs, with the limits and messages of Open; while a
        // question or the chooser is up the window takes none
        if d.modal == Modal::None {
            let all = Rect { x: 0, y: 0, w: ui.w, h: ui.h };
            if let Some(items) = ui.accept_files(all, ui::DragWord::Open, takes) {
                d.pending.extend(items.iter().filter_map(|i| i.path()).map(String::from));
                d.open_pending();
                ui.request_frame();
            }
        }

        if ui.close_requested() {
            if let Some(why) = d.unsaved_text().filter(|_| ui.close_reason() != CloseReason::Close) {
                ui.hold_close(&why);
            }
            // the system may ask again while the place to save is being chosen: that goes on
            if !matches!(d.modal, Modal::SaveAs(Then::Close)) {
                d.proceed(Then::Close, ui);
            }
        }

        // modal dialogs come last
        if d.modal == Modal::None {
            d.pick_language(ui);
        }
        if !matches!(d.modal, Modal::Open | Modal::SaveAs(_)) {
            d.choosing = None; // what it was asked for is no longer wanted
        }
        match d.modal.clone() {
            Modal::None => {}
            Modal::Open => d.choose(ui, None),
            Modal::SaveAs(then) => d.choose(ui, Some(then)),
            Modal::Unsaved(then) => {
                let name = if d.path.is_empty() { "Untitled" } else { fs::file_name(&d.path) };
                match ui.dialog(&format!("Save changes to {}?", name), "", &["Cancel", "Discard", "Save"]) {
                    Some(0) => d.modal = Modal::None,
                    Some(1) => {
                        // given up: the tab goes at once, so that nothing shows as saved which is not
                        if then != Then::Close || !d.close_tab() {
                            d.ed.dirty = false;
                        }
                        d.proceed(then, ui);
                    }
                    Some(_) => {
                        d.modal = Modal::None;
                        if d.save(then) {
                            d.proceed(then, ui);
                        }
                    }
                    None => {}
                }
            }
        }
        // last: the dialog runs inside this call, over what was just drawn
        if do_print && d.modal == Modal::None {
            d.print(ui);
        }
    });
}
