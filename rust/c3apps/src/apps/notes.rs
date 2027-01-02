//! Notes: the notes of `<home>/Notes` in three panes (folders, list, editor). There is no Save command: a
//! note is written a second after the last change to it and at once when it is left (another note, another
//! window, closing). Print (Ctrl+P) prints the open note. See docs/apps/notes.md.

use crate::notestate::{match_range, Autosave};
use crate::notestore::{Entry, Fingerprint, KernelFs, Store, STICKY};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::cell::RefCell;
use meokit::editor::Editor;
use meokit::ui::{self, theme, ListEvent, NavItem, Ui, FILL};
use meokit::{sandbox, sys};

/// The window is 720 x 460 with its frame; `ui::run` takes the size inside the frame.
const WINDOW_W: i32 = 720;
const WINDOW_H: i32 = 460 - meokit::theme_tokens::TITLE_H;
/// Sizes of the design's drawing of this window that no theme token has.
const SEARCH_WIDTH: i32 = 180;
const NOTE_ROW_H: i32 = 40;
/// Width of the folder column (the sidebar and its divider) and of the note list.
const FOLDERS_W: i32 = theme::FILES_SIDEBAR_W + theme::BORDER;
const LIST_W: i32 = theme::SIDEBAR_W;

/// What the folder column shows.
#[derive(Clone, PartialEq)]
enum Place {
    All,
    Folder(String),
    Sticky,
    Trash,
}

#[derive(PartialEq)]
enum Modal {
    None,
    NewFolder,
    EmptyTrash,
}

/// The note in the editor.
struct Open {
    path: String,
    /// What the file held when it was last read or written here.
    seen: Fingerprint,
    /// Too large, not UTF-8 or in the trash: shown, never written.
    read_only: bool,
}

/// The open note as the Print dialog takes it.
struct Printed<'a> {
    name: &'a str,
    lines: Vec<&'a str>,
    current: usize,
    selection: Option<(usize, usize)>,
}

impl<'a> Printed<'a> {
    fn new(name: &'a str, editor: &'a Editor) -> Printed<'a> {
        let text = editor.text.as_str();
        let line_of = |at: usize| text.as_bytes()[..at.min(text.len())].iter().filter(|&&b| b == b'\n').count();
        Printed {
            name,
            lines: text.split('\n').collect(),
            current: line_of(editor.cursor.pos),
            // a selection that ends at the start of a line does not take that line
            selection: editor.cursor.selection().map(|(a, b)| (line_of(a), line_of(b - 1))),
        }
    }
}

impl printkit::text::Lines for Printed<'_> {
    fn name(&self) -> &str {
        self.name
    }

    fn count(&self) -> usize {
        self.lines.len()
    }

    fn line(&mut self, index: usize, out: &mut String, _: &mut Vec<printkit::text::Run>) {
        out.push_str(self.lines.get(index).map_or("", |l| l.trim_end_matches('\r')));
    }

    fn current(&self) -> usize {
        self.current
    }

    fn selection(&self) -> Option<(usize, usize)> {
        self.selection
    }
}

struct Notes {
    store: Store<KernelFs>,
    place: Place,
    /// Folders the user made (not `Sticky`).
    folders: Vec<String>,
    /// How many notes there are in all, in each of `folders`, in `Sticky` and in the trash.
    total: usize,
    in_folder: Vec<usize>,
    stickies: usize,
    trashed: usize,
    entries: Vec<Entry>,
    /// Offset of the first search match of each entry; empty when not searching.
    matches: Vec<usize>,
    open: Option<Open>,
    editor: Editor,
    autosave: Autosave,
    query: String,
    modal: Modal,
    name: String,
    error: String,
    was_focused: bool,
    /// Give the editor the keyboard focus in the next frame.
    focus_editor: bool,
}

fn new_editor(text: &str) -> Editor {
    let mut e = Editor::with_text(text);
    e.line_numbers = false;
    e.wrap = true;
    e.bold_first = true;
    e.pad = Some((theme::CELL_PAD + theme::BORDER, theme::SP2)); // the text starts 8 px after the column line
    e
}

impl Notes {
    fn new(store: Store<KernelFs>) -> Notes {
        let mut n = Notes {
            store,
            place: Place::All,
            folders: Vec::new(),
            total: 0,
            in_folder: Vec::new(),
            stickies: 0,
            trashed: 0,
            entries: Vec::new(),
            matches: Vec::new(),
            open: None,
            editor: new_editor(""),
            autosave: Autosave::default(),
            query: String::new(),
            modal: Modal::None,
            name: String::new(),
            error: String::new(),
            was_focused: true,
            focus_editor: false,
        };
        n.refresh();
        n
    }

    fn report<T>(&mut self, what: &str, r: crate::notestore::Result<T>) -> Option<T> {
        match r {
            Ok(v) => Some(v),
            Err(e) => {
                self.error = format!("{what}: {e:?}");
                None
            }
        }
    }

    /// Read the folders, the counts and the list of the current place again.
    fn refresh(&mut self) {
        self.folders = self.store.folders().unwrap_or_default().into_iter().filter(|f| f != STICKY).collect();
        if matches!(&self.place, Place::Folder(f) if !self.folders.contains(f)) {
            self.place = Place::All;
        }
        let all = self.store.list(None).unwrap_or_default();
        self.total = all.len();
        self.in_folder = self.folders.iter().map(|f| all.iter().filter(|e| &e.folder == f).count()).collect();
        self.stickies = all.iter().filter(|e| e.folder == STICKY).count();
        let trash = self.store.list_trash().unwrap_or_default();
        self.trashed = trash.len();
        self.matches.clear();
        let folder = match &self.place {
            Place::All => None,
            Place::Folder(f) => Some(f.clone()),
            Place::Sticky => Some(String::from(STICKY)),
            Place::Trash => {
                let q = self.query.to_lowercase();
                self.entries = trash;
                self.entries.retain(|e| q.is_empty() || e.title.to_lowercase().contains(&q) || e.preview.to_lowercase().contains(&q));
                return;
            }
        };
        if !self.query.is_empty() {
            let hits = self.store.search(folder.as_deref(), &self.query).unwrap_or_default();
            self.matches = hits.iter().map(|h| h.offset).collect();
            self.entries = hits.into_iter().map(|h| h.entry).collect();
        } else if let Some(folder) = folder {
            self.entries = all.into_iter().filter(|e| e.folder == folder).collect();
        } else {
            self.entries = all;
        }
    }

    fn selected(&self) -> Option<usize> {
        let path = &self.open.as_ref()?.path;
        self.entries.iter().position(|e| &e.path == path)
    }

    /// Write the open note if it has changes. False when it could not be written: the text then stays in
    /// the editor, and the caller must not replace it.
    fn flush(&mut self) -> bool {
        if !self.autosave.pending() {
            return true;
        }
        let Some((path, seen, false)) = self.open.as_ref().map(|o| (o.path.clone(), o.seen, o.read_only)) else {
            self.autosave.clear();
            return true;
        };
        // Changed on disk by someone else (the sticky of this note): keep both versions.
        let changed_elsewhere = self.store.fingerprint(&path).is_ok_and(|now| now != seen);
        let written = if changed_elsewhere {
            let folder = self.entries.iter().find(|e| e.path == path).map(|e| e.folder.clone()).unwrap_or_default();
            if folder == STICKY {
                self.store.create_sticky(&self.editor.text)
            } else {
                self.store.create(&folder, &self.editor.text)
            }
        } else {
            self.store.save(&path, &self.editor.text)
        };
        let Some(to) = self.report("Not saved", written) else { return false };
        self.error = if changed_elsewhere { String::from("Changed elsewhere: saved as a copy") } else { String::new() };
        self.open = Some(Open { path: to, seen: Fingerprint::of(self.editor.text.as_bytes()), read_only: false });
        self.autosave.clear();
        self.refresh();
        true
    }

    /// Put a note into the editor in place of the current one.
    fn show(&mut self, path: &str) {
        if !self.flush() {
            return;
        }
        let loaded = self.store.load(path);
        let Some(note) = self.report("Cannot open", loaded) else { return };
        self.editor = new_editor(&note.text);
        let read_only = note.read_only || self.place == Place::Trash;
        self.open = Some(Open { path: String::from(path), seen: note.fingerprint, read_only });
        self.error.clear();
    }

    fn close_note(&mut self) {
        if self.flush() {
            self.open = None;
            self.editor = new_editor("");
        }
    }

    fn go(&mut self, place: Place) {
        if place != self.place && self.flush() {
            self.place = place;
            self.open = None;
            self.editor = new_editor("");
            self.refresh();
        }
    }

    fn new_note(&mut self) {
        if !self.flush() {
            return;
        }
        if self.place == Place::Trash {
            self.place = Place::All;
        }
        self.query.clear();
        let made = match &self.place {
            Place::Sticky => self.store.create_sticky(""),
            Place::Folder(f) => self.store.create(f, ""),
            _ => self.store.create("", ""),
        };
        let Some(path) = self.report("Cannot create a note", made) else { return };
        self.refresh();
        self.show(&path);
        self.focus_editor = true;
    }

    fn delete(&mut self) {
        let Some(path) = self.open.as_ref().map(|o| o.path.clone()) else { return };
        if !self.flush() {
            return;
        }
        // the save may have renamed the note
        let path = self.open.as_ref().map(|o| o.path.clone()).unwrap_or(path);
        let r = self.store.trash(&path);
        if self.report("Cannot delete", r).is_some() {
            self.close_note();
            self.refresh();
        }
    }

    fn restore(&mut self) {
        let Some(path) = self.open.as_ref().map(|o| o.path.clone()) else { return };
        let r = self.store.restore(&path);
        if self.report("Cannot restore", r).is_some() {
            self.close_note();
            self.refresh();
        }
    }

    /// Show the open note as a sticky: it moves to `Sticky` if it is not there, and Sticky Notes is started.
    fn open_as_sticky(&mut self) {
        if !self.flush() {
            return;
        }
        let Some(mut path) = self.open.as_ref().map(|o| o.path.clone()) else { return };
        if !self.entries.iter().any(|e| e.path == path && e.folder == STICKY) {
            let r = self.store.stick(&path);
            let Some(to) = self.report("Cannot make a sticky", r) else { return };
            path = to;
            if let Some(o) = &mut self.open {
                o.path = path.clone();
            }
            self.refresh();
        }
        let name = meokit::fs::file_name(&path);
        if sys::launch_args("stickynotes", &["--open", name]).is_err() {
            self.error = String::from("Cannot start Sticky Notes");
        }
    }

    /// The window came back to the front: take what others changed, unless there is unsaved text.
    fn reload(&mut self) {
        self.refresh();
        if self.autosave.pending() {
            return;
        }
        let Some((path, seen)) = self.open.as_ref().map(|o| (o.path.clone(), o.seen)) else { return };
        match self.store.fingerprint(&path) {
            Ok(now) if now == seen => {}
            Ok(_) => self.show(&path),
            Err(_) => self.close_note(),
        }
    }

    /// The Print dialog for the open note; its first line is its title, as in the editor.
    fn print(&mut self, ui: &mut Ui) {
        let Some(path) = self.open.as_ref().map(|o| o.path.clone()) else { return };
        let mut note = Printed::new(meokit::fs::file_name(&path), &self.editor);
        let options = printkit::text::Options { bold_first: true, ..Default::default() };
        printkit::dialog::print_text(ui, "Notes", &mut note, options);
        ui.request_frame();
    }

    fn folder_column(&mut self, ui: &mut Ui) {
        let item = |label, color, glyph, count| NavItem { label, color, glyph, count: Some(count) };
        let mut rows = alloc::vec![item("All notes", theme::blue(), "edit", self.total)];
        let mut places = alloc::vec![Place::All];
        for (f, n) in self.folders.iter().zip(&self.in_folder) {
            rows.push(item(f.as_str(), theme::yellow(), "files", *n));
            places.push(Place::Folder(f.clone()));
        }
        rows.push(NavItem { label: "-", color: theme::yellow(), glyph: "", count: None });
        places.push(Place::All);
        rows.push(item(STICKY, theme::pink(), "sticky", self.stickies));
        places.push(Place::Sticky);
        rows.push(item("Trash", theme::blue(), "bin", self.trashed));
        places.push(Place::Trash);
        let mut chosen = places.iter().position(|p| *p == self.place).unwrap_or(0);
        if ui.nav(&rows, &mut chosen, FOLDERS_W) {
            let place = places[chosen].clone();
            drop(rows);
            self.go(place);
        }
    }

    fn note_column(&mut self, ui: &mut Ui) {
        let rows: Vec<(String, String)> = self.entries.iter().map(|e| (e.title.clone(), e.preview.clone())).collect();
        let mut chosen = self.selected();
        match ui.list_two_line(&rows, &self.query, NOTE_ROW_H, &mut chosen, FILL) {
            ListEvent::Select(i) | ListEvent::Open(i) => {
                let path = self.entries[i].path.clone();
                let offset = self.matches.get(i).copied();
                if self.open.as_ref().is_none_or(|o| o.path != path) {
                    self.show(&path);
                }
                // a search result shows where it matched: the caret goes there, the word is marked
                if let Some(at) = offset.filter(|_| self.open.as_ref().is_some_and(|o| o.path == path)) {
                    let (a, _) = match_range(&self.editor.text, at, &self.query);
                    self.editor.select(a, a);
                }
            }
            ListEvent::None => {}
        }
    }

    fn editor_column(&mut self, ui: &mut Ui) {
        if self.open.is_none() {
            return;
        }
        if core::mem::take(&mut self.focus_editor) {
            ui.autofocus();
        }
        self.editor.mark = (!self.query.is_empty()).then(|| self.query.clone());
        if ui.text_area(&mut self.editor, FILL) {
            if self.open.as_ref().is_some_and(|o| o.read_only) {
                // there is no read-only text area: put the file's text back
                if let Some(path) = self.open.as_ref().map(|o| o.path.clone()) {
                    if let Ok(note) = self.store.load(&path) {
                        self.editor = new_editor(&note.text);
                    }
                }
            } else {
                self.autosave.changed(ui.now);
            }
        }
    }

    fn frame(&mut self, ui: &mut Ui) {
        ui.intercept_close(true);
        ui.menubar("Notes", &[ui::Menu::new("File").item("Print...", "Ctrl+P")]);
        if ui.focused && !self.was_focused {
            self.reload();
        }
        self.was_focused = ui.focused;

        let keys = !ui.modal_open();
        let mut new_note = keys && ui.ctrl_key('n');
        let mut new_folder = false;
        let mut third = false;
        let mut fourth = false;
        let trash = self.place == Place::Trash;
        let have = self.open.is_some();
        let before = self.query.clone();

        ui.edge_to_edge();
        let query = &mut self.query;
        let any = !self.entries.is_empty();
        ui.toolbar(|ui| {
            if trash {
                third = ui.tool_button_enabled("Restore", have);
                fourth = ui.tool_button_enabled("Empty Trash", any);
                ui.id_skip(2); // the search field keeps its state in both views
            } else {
                new_note |= ui.glyph_button("plus", true, false);
                new_folder = ui.glyph_button("newfolder", true, false);
                third = ui.glyph_button("sticky", have, false);
                fourth = ui.glyph_button("bin", have, false);
            }
            ui.push_right(SEARCH_WIDTH);
            ui.search_box(query, "Search", SEARCH_WIDTH);
        });
        if self.query != before && self.flush() {
            self.refresh();
        }

        ui.reserve_bottom(theme::STATUS_BAR_H);
        // the three columns need the app one after the other, never at once
        let app = RefCell::new(&mut *self);
        ui.columns(
            FOLDERS_W,
            |ui| app.borrow_mut().folder_column(ui),
            |ui| ui.columns(LIST_W, |ui| app.borrow_mut().note_column(ui), |ui| app.borrow_mut().editor_column(ui)),
        );
        let top = theme::TOOLBAR_H + theme::BORDER;
        let tall = ui.h - top - theme::STATUS_BAR_H;
        ui.canvas().fill(FOLDERS_W + LIST_W, top, theme::BORDER, tall, theme::line());

        if new_note {
            self.new_note();
        }
        if new_folder {
            self.name.clear();
            self.modal = Modal::NewFolder;
        }
        match (trash, third, fourth) {
            (true, true, _) => self.restore(),
            (true, _, true) => self.modal = Modal::EmptyTrash,
            (false, true, _) => self.open_as_sticky(),
            (false, _, true) => self.delete(),
            _ => {}
        }

        if ui.menu_item("File/Print...") {
            self.print(ui);
        }

        // a second after the last change, and at once when the window is left
        if self.autosave.due(ui.now) || (!ui.focused && self.autosave.pending()) {
            self.flush();
        }

        if self.autosave.pending() {
            ui.request_frame_in(self.autosave.wait_ms(ui.now));
        }

        let count = self.entries.len();
        let left = if !self.error.is_empty() {
            self.error.clone()
        } else if !self.query.is_empty() {
            format!("{count} found")
        } else {
            format!("{count} {}", if count == 1 { "note" } else { "notes" })
        };
        let right = match &self.open {
            _ if self.place == Place::Trash => "Read-only",
            Some(o) if o.read_only => "Read-only",
            Some(_) if !self.autosave.pending() => "Saved",
            _ => "",
        };
        ui.status_bar_parts(&left, right, !self.error.is_empty());

        // text that cannot be written keeps the window open; a second close request removes it
        if ui.close_requested() && self.flush() {
            ui.close();
        }

        match self.modal {
            Modal::None => {}
            Modal::NewFolder => match ui.prompt("New folder", "", &mut self.name, "Create") {
                Some(true) => {
                    self.modal = Modal::None;
                    let r = self.store.create_folder(&self.name);
                    if let Some(name) = self.report("Cannot create the folder", r) {
                        self.refresh();
                        self.go(Place::Folder(name));
                    }
                }
                Some(false) => self.modal = Modal::None,
                None => {}
            },
            Modal::EmptyTrash => match ui.dialog_danger("Empty Trash?", "", &["Cancel", "Empty Trash"]) {
                Some(1) => {
                    self.modal = Modal::None;
                    let r = self.store.empty_trash();
                    self.report("Cannot empty the trash", r);
                    self.close_note();
                    self.refresh();
                }
                Some(_) => self.modal = Modal::None,
                None => {}
            },
        }
    }
}

pub fn main(_args: Vec<String>) {
    let root = format!("{}/Notes", sandbox::home_dir().trim_end_matches('/'));
    let store = match Store::open(KernelFs, &root) {
        Ok(s) => s,
        Err(e) => {
            let message = format!("Cannot open {root}: {e:?}");
            sys::print(&message);
            ui::run("Notes", WINDOW_W, WINDOW_H, |ui| ui.label(&message));
            return;
        }
    };
    let mut notes = Notes::new(store);
    ui::run("Notes", WINDOW_W, WINDOW_H, |ui| notes.frame(ui));
}
