//! The right pane while a contact is only looked at.

use crate::form::birthday_shown;
use crate::store::Contact;
use crate::{draw_marked, tile};
use alloc::string::String;
use alloc::vec::Vec;
use vcard::Query;
use meokit::gfx::{font_height, text_width, Font};
use crate::outgoing;
use meokit::ui::{fit_text, theme, wrap_text, Rect, Ui, FILL};

pub const PAD: i32 = 12;
/// Between an address and its envelope button (the design has 8).
const MAIL_GAP: i32 = 8;
pub const TILE: i32 = 48;
/// The column of labels; in the form it holds the dropdown, wide enough for "mobile".
pub const LABEL_W: i32 = 80;
/// Above the tile, and between the tile and the line under it.
pub const TOP: i32 = 8;
const UNDER_TILE: i32 = 6;
/// Down to the space of the divider under the head, which has its line in the middle.
pub const HEAD_H: i32 = TOP + TILE + UNDER_TILE - DIVIDER_H / 2;
/// The name and the company, one line each beside the tile.
const HEAD_LINE_H: i32 = 22;
const LINE_H: i32 = 24;
pub const DIVIDER_H: i32 = 9;

enum Item {
    Divider,
    /// A label (on the first line of a value), one line of the value, and how a search looks at it.
    Line(&'static str, String, Searched),
}

/// Whether search looks at a value, and whether as a phone number.
#[derive(Clone, Copy)]
enum Searched {
    No,
    Text,
    Phone,
    /// The first line of the email with this index: it has the button that writes to it.
    Email(usize),
}

/// What the user asked for in the pane.
pub enum Event {
    None,
    Edit,
    /// Write to the email with this index.
    WriteEmail(usize),
}


/// The lines under the head, the values wrapped to `width`.
fn items(contact: &Contact, width: i32, mail_w: i32) -> Vec<Item> {
    let card = &contact.card;
    let mut out = Vec::new();
    let add = |out: &mut Vec<Item>, label: &'static str, value: &str, searched: Searched| {
        for (i, line) in wrap_text(Font::Body, value, width).into_iter().enumerate() {
            out.push(Item::Line(if i == 0 { label } else { "" }, line, searched));
        }
    };
    for (i, e) in card.emails.iter().enumerate() {
        if outgoing::mail_address(&e.value).is_some() {
            // one line, cut at the end with room for the button, so that the button stays in the pane
            let shown = fit_text(Font::Body, &e.value, width - mail_w - MAIL_GAP);
            out.push(Item::Line(e.label.name(), shown, Searched::Email(i)));
        } else {
            add(&mut out, e.label.name(), &e.value, Searched::Text);
        }
    }
    for p in &card.phones {
        add(&mut out, p.label.name(), &p.value, Searched::Phone);
    }
    let address = card.address_line();
    if !address.is_empty() {
        add(&mut out, "address", &address, Searched::No);
    }
    if !card.birthday.is_empty() {
        add(&mut out, "birthday", &birthday_shown(&card.birthday), Searched::No);
    }
    if !card.note.is_empty() {
        // the line under the head is there already: a second one only when something stands above the note
        if !out.is_empty() {
            out.push(Item::Divider);
        }
        add(&mut out, "note", &card.note, Searched::No);
    }
    out
}

/// Draws the pane into `r` and says what was pressed.
pub fn show(ui: &mut Ui, r: Rect, contact: &Contact, query: &Query) -> Event {
    let value_w = r.w - 2 * PAD - LABEL_W - theme::LABEL_GAP - theme::SCROLL_W;
    let mail_w = ui.button_width("");
    let items = items(contact, value_w, mail_w);
    let height = |i: &Item| match i {
        Item::Divider => DIVIDER_H,
        Item::Line(..) => LINE_H,
    };
    let content = HEAD_H + DIVIDER_H + items.iter().map(height).sum::<i32>() + PAD;
    let mut event = Event::None;
    ui.region(r, |ui| {
        ui.scroll_view(FILL, content, LINE_H, |ui, view| {
            let (x, w) = (view.rect.x + PAD, view.rect.w - 2 * PAD);
            let top = view.screen_y(0);
            tile(ui, Rect { x, y: top + TOP, w: TILE, h: TILE }, &contact.name, &contact.name, Font::Large);
            let button = ui.button_width("Edit");
            if ui.button_at(x + w - button, top + TOP + (TILE - theme::CTRL_H) / 2, "Edit") {
                event = Event::Edit;
            }
            let text_x = x + TILE + PAD;
            let y = top + TOP + (TILE - 2 * HEAD_LINE_H) / 2;
            let name = Rect { x: text_x, y, w: x + w - button - PAD - text_x, h: HEAD_LINE_H };
            let marks = query.ranges(&contact.name, false);
            draw_marked(ui, Font::Bold, name, &contact.name, &marks, theme::fg());
            let company = &contact.card.company;
            // a contact with only a company is called by it: it is not written twice
            if *company != contact.name {
                let under = Rect { y: name.y + HEAD_LINE_H, ..name };
                draw_marked(ui, Font::Body, under, company, &query.ranges(company, false), theme::text2());
            }
            let mut y = top + HEAD_H;
            divider(ui, x, y, w);
            y += DIVIDER_H;
            for item in &items {
                match item {
                    Item::Divider => divider(ui, x, y, w),
                    Item::Line(label, value, searched) => {
                        let lw = meokit::gfx::text_width(Font::Small, label);
                        let ly = y + (LINE_H - font_height(Font::Small)) / 2;
                        ui.canvas().text(Font::Small, x + LABEL_W - lw, ly, label, theme::text2());
                        let at = Rect { x: x + LABEL_W + theme::LABEL_GAP, y, w: value_w, h: LINE_H };
                        let marks = match searched {
                            Searched::No => Vec::new(),
                            Searched::Text | Searched::Email(_) => query.ranges(value, false),
                            Searched::Phone => query.ranges(value, true),
                        };
                        draw_marked(ui, Font::Body, at, value, &marks, theme::fg());
                        if let Searched::Email(i) = *searched {
                            let bx = at.x + text_width(Font::Body, value) + MAIL_GAP;
                            if mail_button(ui, bx, y + (LINE_H - theme::CTRL_H) / 2) {
                                event = Event::WriteEmail(i);
                            }
                        }
                    }
                }
                y += height(item);
            }
        });
    });
    event
}

/// The small button with an envelope after an email address. The toolkit has no envelope icon, so it is drawn
/// over an empty button: an outline and the two lines of the flap.
fn mail_button(ui: &mut Ui, x: i32, y: i32) -> bool {
    let w = ui.button_width("");
    let pressed = ui.button_at(x, y, "");
    let (ew, eh) = (10, 7);
    let (ex, ey) = (x + (w - ew) / 2, y + (theme::CTRL_H - eh) / 2);
    let ink = theme::fg();
    let c = ui.canvas();
    c.fill(ex, ey, ew, 1, ink);
    c.fill(ex, ey + eh - 1, ew, 1, ink);
    c.fill(ex, ey, 1, eh, ink);
    c.fill(ex + ew - 1, ey, 1, eh, ink);
    c.line(ex + 1, ey + 1, ex + ew / 2, ey + eh / 2 + 1, 1, ink);
    c.line(ex + ew - 2, ey + 1, ex + ew / 2 - 1, ey + eh / 2 + 1, 1, ink);
    pressed
}

pub fn divider(ui: &mut Ui, x: i32, y: i32, w: i32) {
    ui.canvas().fill(x, y + DIVIDER_H / 2, w, theme::BORDER, theme::line());
}
