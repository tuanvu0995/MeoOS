//! Contacts: the people the user knows, one vCard file each. docs/apps/contacts.md describes the app and its files.
//!
//! The format, order and search are the `vcard` crate (docs/apps/vcard.md). `book.rs` (tiles, duplicates), `form.rs`
//! (the edit form) and `incoming.rs` (what another app hands over) need no screen and are tested on the host
//! (`hosttest.rs`), as is `outgoing.rs` (what "Write email" hands to Mail); `store.rs` keeps the files; `list.rs`, `detail.rs` and `edit.rs` draw the window,
//! `dialogs.rs` asks and `menus.rs` has the menus.
#![no_std]
#![no_main]

extern crate alloc;

mod book;
mod detail;
mod dialogs;
mod edit;
mod form;
mod incoming;
mod list;
mod menus;
mod outgoing;
mod store;

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use dialogs::Modal;
use edit::Editing;
use incoming::Incoming;
use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::theme_tokens::DS_DARK_DANGER;
use meokit::ui::{self, fit_text, key, theme, DragWord, Icon, Rect, Ui};
use store::Store;
use vcard::Query;

const WIDTH: i32 = 720;
const HEIGHT: i32 = 456;
const MIN_W: i32 = 560;
const MIN_H: i32 = 320;
const SEARCH_W: i32 = 184;
/// The 10 px X that clears the search field.
const CLEAR_W: i32 = 10;

/// Where the app goes once the form is left.
#[derive(Clone)]
pub enum Next {
    View,
    New,
    Select(String),
    Close,
    /// Show what another app handed over.
    Handed(Incoming),
}

struct App {
    store: Store,
    search: String,
    /// The file of the selected contact.
    selected: Option<String>,
    editing: Option<Editing>,
    modal: Modal,
    /// Files to be imported, each with its own question; the next one last.
    to_import: Vec<String>,
    /// What another app handed over, until nothing else is being asked.
    handed: incoming::Waiting,
    /// The system said that an item waits, and it was not fetched yet.
    handoff_waits: bool,
    /// Scroll the list to the selection.
    reveal: bool,
    /// Give the search field the keyboard.
    find: bool,
    /// Why the last write failed.
    error: String,
}

/// A rounded square with the first letter of `name`, in the colour of `colored_by` (the saved name).
fn tile(ui: &mut Ui, r: Rect, name: &str, colored_by: &str, font: Font) {
    // the red is the lighter one in both themes: the letter on it is dark
    let red = DS_DARK_DANGER;
    let colors: [Color; book::TILE_COLORS] =
        [theme::yellow(), theme::pink(), theme::teal(), theme::green(), theme::blue(), red];
    let letter = book::initial(name);
    let x = r.x + (r.w - text_width(font, &letter)) / 2;
    let y = r.y + (r.h - font_height(font)) / 2;
    ui.canvas().rrect(r.x, r.y, r.w, r.h, theme::RADIUS, colors[book::tile_color(colored_by)]);
    ui.canvas().text(font, x, y, &letter, theme::on_accent());
}

/// One line of text in `r`, cut with "…" when it does not fit, with the byte ranges `marks` highlighted.
fn draw_marked(ui: &mut Ui, font: Font, r: Rect, text: &str, marks: &[(usize, usize)], ink: Color) {
    if r.w <= 0 {
        return;
    }
    let fitted = fit_text(font, text, r.w);
    // only what is left of the text itself can be marked
    let kept = if fitted == text { text.len() } else { fitted.strip_suffix('…').map_or(0, str::len) };
    let y = r.y + (r.h - font_height(font)) / 2;
    ui.canvas().text(font, r.x, y, &fitted, ink);
    for &(from, to) in marks {
        let to = to.min(kept);
        let (Some(before), Some(part)) = (text.get(..from), text.get(from..to)) else { continue };
        let x = r.x + text_width(font, before);
        ui.canvas().fill(x, y, text_width(font, part), font_height(font), theme::yellow());
        ui.canvas().text(font, x, y, part, theme::on_accent());
    }
}

/// The search field, with an X to clear it once something is typed. True when the text changed.
fn search_field(ui: &mut Ui, text: &mut String) -> bool {
    let r = ui.place(SEARCH_W, theme::CTRL_H);
    let mut changed = false;
    ui.region(r, |ui| {
        // the text stops where the X begins
        ui.end_inset(CLEAR_W + theme::CELL_PAD);
        changed = ui.search_field_w(text, "Search", r.w).0;
    });
    if text.is_empty() {
        return changed;
    }
    // inside the two lines of the focus frame; asked after the field, so that the press is the X's
    let edge = 2 * theme::BORDER;
    let x = Rect { x: r.x + r.w - edge - CLEAR_W - theme::CELL_PAD, y: r.y + edge, w: CLEAR_W + theme::CELL_PAD, h: r.h - 2 * edge };
    let area = ui.area(x);
    let ink = if area.hover { theme::fg() } else { theme::text2() };
    ui.canvas().icon10("close", x.x, r.y + (r.h - CLEAR_W) / 2, ink);
    if area.clicked {
        text.clear();
        changed = true;
    }
    changed
}

fn is_vcf(name: &str) -> bool {
    name.len() >= 4 && name.as_bytes()[name.len() - 4..].eq_ignore_ascii_case(b".vcf")
}

impl App {
    /// The selected contact, while it still exists.
    fn picked(&self) -> Option<String> {
        self.selected.clone().filter(|f| self.store.find(f).is_some())
    }

    fn select(&mut self, file: String) {
        self.selected = Some(file);
        self.reveal = true;
    }

    fn edit_picked(&mut self) {
        if self.editing.is_some() {
            return;
        }
        if let Some(c) = self.selected.as_deref().and_then(|f| self.store.find(f)) {
            self.editing = Some(Editing::new(Some(c.file.clone()), c.card.clone()));
        }
    }

    /// Goes to `next`, after asking if typed changes would be lost.
    fn leave(&mut self, ui: &mut Ui, next: Next) {
        if self.editing.as_ref().is_some_and(Editing::changed) {
            self.modal = Modal::Discard(next);
        } else {
            self.editing = None;
            ui.blur();
            self.go(ui, next);
        }
        ui.request_frame();
    }

    fn go(&mut self, ui: &mut Ui, next: Next) {
        match next {
            Next::View => {}
            Next::New => self.editing = Some(Editing::new(None, Default::default())),
            Next::Select(file) => self.select(file),
            Next::Close => ui.close(),
            Next::Handed(Incoming::New(card)) => self.editing = Some(Editing::handed(*card)),
            Next::Handed(Incoming::Import { cards, bad }) => self.offer_import(cards, bad),
            Next::Handed(Incoming::Problem(why)) => self.modal = Modal::Message(why.into()),
        }
        ui.request_frame();
    }

    fn save(&mut self, ui: &mut Ui) {
        let Some(editing) = self.editing.as_mut() else { return };
        let card = match editing.card() {
            Ok(card) => card,
            Err(e) => {
                editing.error = e;
                return;
            }
        };
        let file = editing.file.clone();
        match self.store.save(file.as_deref(), card) {
            Ok(file) => {
                self.editing = None;
                self.error.clear();
                ui.blur();
                // a new contact that the search would hide is shown
                self.search.clear();
                self.select(file);
            }
            Err(e) => self.error = e,
        }
    }

    fn ask_delete(&mut self) {
        if self.editing.is_none() {
            if let Some(file) = self.picked() {
                self.modal = Modal::Delete(file);
            }
        }
    }

    fn delete(&mut self, file: &str) {
        let at = self.store.contacts.iter().position(|c| c.file == file);
        match self.store.delete(file) {
            Ok(()) => {
                self.error.clear();
                // the one that took its place
                let at = at.unwrap_or(0).min(self.store.contacts.len().saturating_sub(1));
                self.selected = self.store.contacts.get(at).map(|c| c.file.clone());
            }
            Err(e) => self.error = e,
        }
    }

    fn pick_import(&mut self) {
        if self.editing.is_none() {
            self.modal = Modal::PickImport(None);
        }
    }

    fn pick_export(&mut self, file: Option<String>) {
        self.modal = Modal::PickExport { file, chooser: None };
    }

    /// The `.vcf` files among the arguments of a start, or of one handed to the running app.
    fn open(&mut self, args: &[String]) {
        self.to_import.extend(args.iter().filter(|a| is_vcf(a)).rev().cloned());
    }

    fn keys(&mut self, ui: &mut Ui) {
        let Some(k) = ui.key_pressed().filter(|k| k.plain()) else { return };
        if self.editing.is_some() {
            if k.code == key::ESC {
                self.leave(ui, Next::View);
            }
            return;
        }
        match k.code {
            key::UP => self.step(-1),
            key::DOWN => self.step(1),
            key::DELETE if !ui.text_focused() => self.ask_delete(),
            key::ENTER if !ui.text_focused() => self.edit_picked(),
            key::ESC => self.search.clear(),
            _ => return,
        }
        ui.request_frame();
    }

    /// Moves the selection by one among the contacts shown.
    fn step(&mut self, by: isize) {
        let query = Query::new(&self.search);
        let shown: Vec<&str> = self
            .store
            .contacts
            .iter()
            .filter(|c| query.is_empty() || query.matches(&c.card))
            .map(|c| c.file.as_str())
            .collect();
        let at = shown.iter().position(|&f| Some(f) == self.selected.as_deref());
        let to = at.map_or(0, |i| i.saturating_add_signed(by).min(shown.len().saturating_sub(1)));
        if let Some(file) = shown.get(to).map(|f| f.to_string()) {
            self.select(file);
        }
    }

    fn toolbar(&mut self, ui: &mut Ui) {
        let can_delete = self.editing.is_none() && self.picked().is_some();
        let (mut new, mut delete) = (false, false);
        let find = core::mem::take(&mut self.find);
        let search = &mut self.search;
        let mut typed = false;
        ui.toolbar(|ui| {
            new = ui.glyph_button("plus", true, false);
            delete = ui.icon_button(Icon::Bin, can_delete);
            ui.push_right(SEARCH_W);
            if find {
                ui.autofocus();
            }
            typed = search_field(ui, search);
        });
        if new {
            self.leave(ui, Next::New);
        }
        if delete {
            ui.blur();
            self.ask_delete();
        }
        if typed || find {
            ui.request_frame();
        }
    }

    /// While a search hides the selected contact, the first result is selected and shown.
    fn follow_search(&mut self, query: &Query) {
        if query.is_empty() || self.editing.is_some() {
            return;
        }
        let selected = self.selected.as_deref().and_then(|f| self.store.find(f));
        if selected.is_some_and(|c| query.matches(&c.card)) {
            return;
        }
        if let Some(file) = self.store.contacts.iter().find(|c| query.matches(&c.card)).map(|c| c.file.clone()) {
            self.select(file);
        }
    }

    fn status(&mut self, ui: &mut Ui, query: &Query) {
        if !self.error.is_empty() {
            ui.status_bar_parts(&self.error, "", true);
            return;
        }
        let text = if query.is_empty() {
            let n = self.store.contacts.len();
            format!("{n} contact{}", if n == 1 { "" } else { "s" })
        } else {
            format!("{} found", self.store.contacts.iter().filter(|c| query.matches(&c.card)).count())
        };
        match self.store.unreadable {
            0 => ui.status_bar(&text),
            n => ui.status_bar_warning(&format!("{n} cannot be read"), &text),
        }
    }

    /// Nothing to list: the two ways to begin, in the right part.
    fn empty(&mut self, ui: &mut Ui, body: Rect) {
        let text = "No contacts";
        let y = body.y + body.h / 2 - theme::ROW_H;
        let x = body.x + (body.w - text_width(Font::Body, text)) / 2;
        ui.canvas().text(Font::Body, x, y, text, theme::text2());
        let w = ui.button_width("Import...") + theme::ROW_GAP + ui.button_width("New contact");
        let r = Rect { x: body.x + (body.w - w) / 2, y: y + theme::ROW_H + theme::SP3, w, h: theme::CTRL_H };
        let (mut import, mut new) = (false, false);
        ui.region(r, |ui| {
            ui.row(|ui| {
                import = ui.button("Import...");
                new = ui.primary_button("New contact");
            });
        });
        if import {
            self.pick_import();
            ui.request_frame();
        }
        if new {
            self.leave(ui, Next::New);
        }
    }

    fn body(&mut self, ui: &mut Ui, body: Rect, query: &Query) {
        let left = Rect { w: list::WIDTH, ..body };
        let right = Rect { x: body.x + left.w + theme::BORDER, w: body.w - left.w - theme::BORDER, ..body };
        ui.canvas().fill(left.x + left.w, body.y, theme::BORDER, body.h, theme::line());
        let reveal = core::mem::take(&mut self.reveal);
        // while a new contact is filled in, no row is marked: the earlier one is again after Cancel
        let marked = self.selected.as_deref().filter(|_| !self.editing.as_ref().is_some_and(|e| e.file.is_none()));
        let event = list::show(ui, left, &self.store, query, marked, reveal);
        match event {
            list::Event::None => {}
            list::Event::Select(file) => self.leave(ui, Next::Select(file)),
            list::Event::Edit(file) => {
                if self.editing.is_none() {
                    self.select(file);
                    self.edit_picked();
                    ui.request_frame();
                }
            }
            list::Event::Menu(file, x, y) => {
                if self.editing.is_none() {
                    self.select(file.clone());
                    self.modal = Modal::RowMenu(file, x, y);
                    ui.request_frame();
                }
            }
        }
        if self.store.contacts.is_empty() && self.editing.is_none() {
            self.empty(ui, right);
        } else if let Some(editing) = self.editing.as_mut() {
            match editing.show(ui, right) {
                edit::Event::None => {}
                edit::Event::Save => {
                    self.save(ui);
                    ui.request_frame();
                }
                edit::Event::Cancel => self.leave(ui, Next::View),
                edit::Event::AddField(x, y) => {
                    self.modal = Modal::AddField(x, y);
                    ui.request_frame();
                }
            }
        } else if let Some(contact) = self.selected.as_deref().and_then(|f| self.store.find(f)) {
            match detail::show(ui, right, contact, query) {
                detail::Event::Edit => {
                    ui.blur();
                    self.edit_picked();
                    ui.request_frame();
                }
                detail::Event::WriteEmail(i) => {
                    let file = contact.file.clone();
                    self.write_email(&file, i);
                    ui.request_frame();
                }
                detail::Event::None => {}
            }
        }
    }

    fn frame(&mut self, ui: &mut Ui) {
        ui.min_size(MIN_W, MIN_H);
        self.menus(ui);
        let paths = ui.open_requested_paths();
        self.open(&paths);
        // everything the system holds is fetched and kept in order, for it drops an item after 60 s
        self.handoff_waits |= ui.handoff_requested();
        if self.handed.has_room() && core::mem::take(&mut self.handoff_waits) {
            self.take_handed();
            ui.request_frame();
        }
        ui.intercept_close(self.editing.as_ref().is_some_and(Editing::changed));
        if ui.close_requested() {
            // the question about the close replaces "Discard changes?"; a received card that waited behind it
            // goes back to wait, so that the Cancel does not lose it
            if let Modal::Discard(Next::Handed(item)) = &self.modal {
                self.handed.put_back(item.clone());
            }
            self.leave(ui, Next::Close);
        }
        // a file waits while something is asked or typed
        let free = matches!(self.modal, Modal::None) && !ui.modal_open();
        if let Some(handed) = if free { self.handed.next() } else { None } {
            // asks first when typed changes would be lost
            self.leave(ui, Next::Handed(handed));
        } else if free && self.editing.is_none() {
            if let Some(path) = self.to_import.pop() {
                self.ask_import(&path);
                ui.request_frame();
            }
        }
        ui.edge_to_edge();
        if matches!(self.modal, Modal::None) && !ui.modal_open() {
            self.menu_choices(ui);
            self.keys(ui);
        }
        self.toolbar(ui);
        let query = Query::new(&self.search);
        self.follow_search(&query);
        let height = ui.height_available() - theme::STATUS_BAR_H;
        let width = ui.width_available();
        let body = ui.place(width, height);
        // while the file chooser is up, the window behind it does nothing
        if matches!(self.modal, Modal::PickImport(_) | Modal::PickExport { .. }) {
            ui.ignore_input();
        }
        self.body(ui, body, &query);
        self.status(ui, &query);
        if matches!(self.modal, Modal::None) && self.editing.is_none() {
            let window = Rect { x: 0, y: 0, w: ui.w, h: ui.h };
            if let Some(items) = ui.accept_files(window, DragWord::Open, is_vcf) {
                self.to_import.extend(items.iter().rev().filter_map(|i| i.path().map(String::from)));
                ui.request_frame();
            }
        }
        self.dialogs(ui);
        let handed_next = !self.handed.is_empty() && matches!(self.modal, Modal::None);
        if handed_next || (!self.to_import.is_empty() && self.editing.is_none()) {
            ui.request_frame();
        }
    }
}

fn run(args: Vec<String>) {
    let store = Store::load();
    let selected = store.contacts.first().map(|c| c.file.clone());
    let mut app = App {
        store,
        search: String::new(),
        selected,
        editing: None,
        modal: Modal::None,
        to_import: Vec::new(),
        handed: Default::default(),
        handoff_waits: false,
        reveal: false,
        find: false,
        error: String::new(),
    };
    app.open(&args);
    app.take_handed();
    ui::run("Contacts", WIDTH, HEIGHT, |ui| app.frame(ui));
}

meokit::app!(run);
