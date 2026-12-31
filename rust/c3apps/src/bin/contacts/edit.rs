//! The right pane while a contact is changed or made.

use crate::detail::{divider, DIVIDER_H, HEAD_H, LABEL_W, PAD, TILE, TOP};
use crate::form::{Draft, Row};
use vcard::{Card, Label};
use crate::tile;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::editor::Editor;
use meokit::gfx::{font_height, text_width, Font};
use meokit::ui::{theme, Icon, Rect, Ui, FILL};

const STEP: i32 = theme::CTRL_H + theme::SP4;
const NOTE_H: i32 = 72;
/// The first and last name, one under the other beside the tile.
const NAME_W: i32 = 208;
const NAME_GAP: i32 = theme::SP2;
const FOOT_H: i32 = theme::CTRL_H + 2 * theme::SP4;
const X_W: i32 = 20;
/// "+ Add field": the items of its menu, in this order.
pub const FIELDS: [&str; 6] = ["Email", "Phone", "Company", "Address", "Birthday", "Note"];

/// A contact being changed.
pub struct Editing {
    /// `None`: a new one.
    pub file: Option<String>,
    pub base: Card,
    pub draft: Draft,
    first: Draft,
    /// What the form holds came from another app: it is lost if not saved, typed in or not.
    from_elsewhere: bool,
    pub note: Editor,
    pub error: &'static str,
    /// Give the first name the keyboard in the next frame.
    focus: bool,
}

/// What the user asked for in the pane.
pub enum Event {
    None,
    Save,
    Cancel,
    /// Open the menu of fields at this place.
    AddField(i32, i32),
}

impl Editing {
    pub fn new(file: Option<String>, base: Card) -> Editing {
        let draft = if file.is_some() { Draft::of(&base) } else { Draft::new() };
        let mut note = Editor::new();
        note.line_numbers = false;
        note.wrap = true;
        note.small = true;
        note.radius = theme::RADIUS;
        note.set_text(&draft.note);
        Editing { file, base, first: draft.clone(), from_elsewhere: false, draft, note, error: "", focus: true }
    }

    /// The form of a new contact, filled from a card another app handed over.
    pub fn handed(card: Card) -> Editing {
        let mut editing = Editing::new(None, Card::default());
        editing.draft = Draft::of(&card);
        editing.note.set_text(&editing.draft.note);
        editing.base = card;
        editing.from_elsewhere = true;
        editing
    }

    pub fn changed(&self) -> bool {
        self.from_elsewhere || self.draft != self.first || self.note.text != self.first.note
    }

    /// The card as the form stands.
    pub fn card(&mut self) -> Result<Card, &'static str> {
        self.draft.note = self.note.text.clone();
        self.draft.apply(&self.base)
    }

    /// Which items of the menu of fields can be chosen.
    pub fn menu_items(&self) -> Vec<&'static str> {
        let d = &self.draft;
        let taken = [false, false, d.has_company, d.has_address, d.has_birthday, d.has_note];
        let grey = ["!Email", "!Phone", "!Company", "!Address", "!Birthday", "!Note"];
        (0..FIELDS.len()).map(|i| if taken[i] { grey[i] } else { FIELDS[i] }).collect()
    }

    pub fn add_field(&mut self, i: usize) {
        let d = &mut self.draft;
        match i {
            0 => d.emails.push(Row::empty(Label::Work)),
            1 => d.phones.push(Row::empty(Label::Work)),
            2 => d.has_company = true,
            3 => d.has_address = true,
            4 => d.has_birthday = true,
            5 => d.has_note = true,
            _ => {}
        }
    }

    fn content_height(&self) -> i32 {
        let d = &self.draft;
        let lines = d.emails.len() + d.phones.len() + [d.has_company, d.has_address, d.has_birthday].iter().filter(|&&b| b).count();
        let note = if d.has_note { NOTE_H + theme::SP4 } else { 0 };
        HEAD_H + DIVIDER_H + lines as i32 * STEP + note + STEP + PAD
    }

    pub fn show(&mut self, ui: &mut Ui, r: Rect) -> Event {
        let mut event = Event::None;
        let form = Rect { h: r.h - FOOT_H, ..r };
        let content = self.content_height();
        ui.region(form, |ui| {
            ui.scroll_view(FILL, content, STEP, |ui, view| {
                let (x, w) = (view.rect.x + PAD, view.rect.w - 2 * PAD);
                let mut y = view.screen_y(0);
                let typed = [self.draft.first.trim(), self.draft.last.trim()].join(" ");
                let typed = match typed.trim() {
                    "" => self.draft.company.trim(),
                    name => name,
                };
                // the colour is that of the saved name until Save
                let saved = self.base.display_name();
                tile(ui, Rect { x, y: y + TOP, w: TILE, h: TILE }, typed, &saved, Font::Large);
                let fx = x + TILE + PAD;
                let fw = NAME_W.min(x + w - fx);
                let fy = y + TOP + (TILE - 2 * theme::CTRL_H - NAME_GAP) / 2;
                if core::mem::take(&mut self.focus) {
                    ui.autofocus();
                }
                field(ui, Rect { x: fx, y: fy, w: fw, h: theme::CTRL_H }, &mut self.draft.first, "First name");
                let last = Rect { x: fx, y: fy + theme::CTRL_H + NAME_GAP, w: fw, h: theme::CTRL_H };
                field(ui, last, &mut self.draft.last, "Last name");
                y += HEAD_H;
                divider(ui, x, y, w);
                y += DIVIDER_H;

                let value_x = x + LABEL_W + theme::LABEL_GAP;
                let value_w = x + w - value_x - X_W - theme::ROW_GAP;
                let value = |y: i32| Rect { x: value_x, y, w: value_w, h: theme::CTRL_H };
                let cross = |y: i32| Rect { x: value_x + value_w + theme::ROW_GAP, y, w: X_W, h: theme::CTRL_H };
                let labels = Label::ALL.map(Label::name);
                let mut removed = false;
                let d = &mut self.draft;
                if d.has_company {
                    right_label(ui, x, y, "company");
                    field(ui, value(y), &mut d.company, "Company");
                    if remove(ui, cross(y)) {
                        d.has_company = false;
                        d.company.clear();
                        removed = true;
                    }
                    y += STEP;
                }
                for (rows, hint) in [(&mut self.draft.emails, "Email"), (&mut self.draft.phones, "Phone")] {
                    let mut gone = None;
                    for (i, row) in rows.iter_mut().enumerate() {
                        ui.region(Rect { x, y, w: LABEL_W, h: theme::CTRL_H }, |ui| {
                            ui.dropdown_w(&labels, &mut row.label, LABEL_W);
                        });
                        field(ui, value(y), &mut row.value, hint);
                        if remove(ui, cross(y)) {
                            gone = Some(i);
                        }
                        y += STEP;
                    }
                    if let Some(i) = gone {
                        rows.remove(i);
                        removed = true;
                    }
                }
                let d = &mut self.draft;
                for (has, text, label, hint) in [
                    (&mut d.has_address, &mut d.address, "address", "Address"),
                    (&mut d.has_birthday, &mut d.birthday, "birthday", "Day Month Year"),
                ] {
                    if !*has {
                        continue;
                    }
                    right_label(ui, x, y, label);
                    field(ui, value(y), text, hint);
                    if remove(ui, cross(y)) {
                        *has = false;
                        text.clear();
                        removed = true;
                    }
                    y += STEP;
                }
                if d.has_note {
                    right_label(ui, x, y, "note");
                    let note = &mut self.note;
                    ui.region(Rect { h: NOTE_H, ..value(y) }, |ui| {
                        ui.text_area(note, NOTE_H);
                    });
                    if remove(ui, cross(y)) {
                        d.has_note = false;
                        note.set_text("");
                        removed = true;
                    }
                    y += NOTE_H + theme::SP4;
                }
                ui.region(Rect { x: value_x, y, w: value_w, h: theme::CTRL_H }, |ui| {
                    if ui.button("+ Add field") {
                        let (mx, my) = ui.mouse;
                        event = Event::AddField(mx, my);
                    }
                });
                // the keyboard goes by the order of the fields, which just changed
                if removed {
                    ui.blur();
                    ui.request_frame();
                }
            });
        });
        let foot = Rect { x: r.x + PAD, y: r.y + form.h + theme::SP4, w: r.w - 2 * PAD, h: theme::CTRL_H };
        if !self.error.is_empty() {
            let ty = foot.y + (foot.h - font_height(Font::Small)) / 2;
            ui.canvas().text(Font::Small, foot.x, ty, self.error, theme::text_red());
        }
        ui.region(foot, |ui| {
            ui.row(|ui| {
                let buttons = ui.button_width("Cancel") + theme::ROW_GAP + ui.button_width("Save");
                ui.push_right(buttons);
                if ui.button("Cancel") {
                    event = Event::Cancel;
                }
                if ui.primary_button("Save") {
                    event = Event::Save;
                }
            });
        });
        event
    }
}

fn field(ui: &mut Ui, r: Rect, text: &mut String, hint: &str) {
    ui.region(r, |ui| {
        ui.search_field_w(text, hint, r.w);
    });
}

fn remove(ui: &mut Ui, r: Rect) -> bool {
    let mut pressed = false;
    ui.region(r, |ui| pressed = ui.icon_button_w(Icon::Close, X_W));
    pressed
}

fn right_label(ui: &mut Ui, x: i32, y: i32, label: &str) {
    let lx = x + LABEL_W - text_width(Font::Small, label);
    let ty = y + (theme::CTRL_H - font_height(Font::Small)) / 2;
    ui.canvas().text(Font::Small, lx, ty, label, theme::text2());
}
