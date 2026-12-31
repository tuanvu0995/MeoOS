//! The left column: the contacts under their letters, the letter of the top row held at the top.

use crate::store::{Contact, Store};
use crate::{draw_marked, tile};
use alloc::string::String;
use alloc::vec::Vec;
use meokit::gfx::{font_height, Font};
use meokit::ui::{theme, Rect, ScrollView, Ui, FILL};
use vcard::Query;

pub const WIDTH: i32 = 208;
const HEADER_H: i32 = 20;
const ROW_H: i32 = theme::ROW_H;
const TILE: i32 = 16;

#[derive(Clone, Copy)]
enum Line<'a> {
    Letter(char),
    Contact(&'a Contact),
}

fn height(line: &Line) -> i32 {
    match line {
        Line::Letter(_) => HEADER_H,
        Line::Contact(_) => ROW_H,
    }
}

/// What the user did in the list.
pub enum Event {
    None,
    Select(String),
    Edit(String),
    Menu(String, i32, i32),
}

/// Draws the list into `r`. `reveal`: scroll the selected row into view.
pub fn show(ui: &mut Ui, r: Rect, store: &Store, query: &Query, selected: Option<&str>, reveal: bool) -> Event {
    let mut lines: Vec<(i32, Line)> = Vec::new();
    let (mut y, mut letter) = (0, None);
    for contact in store.contacts.iter().filter(|c| query.is_empty() || query.matches(&c.card)) {
        let of = vcard::letter(&contact.key);
        if letter != Some(of) {
            letter = Some(of);
            lines.push((y, Line::Letter(of)));
            y += HEADER_H;
        }
        lines.push((y, Line::Contact(contact)));
        y += ROW_H;
    }
    let content = y;
    let mut event = Event::None;
    ui.region(r, |ui| {
        ui.scroll_view(FILL, content, ROW_H, |ui, view| {
            if reveal {
                let at = lines.iter().find(|(_, l)| matches!(l, Line::Contact(c) if Some(c.file.as_str()) == selected));
                if let Some(&(y, _)) = at {
                    view.reveal(y - HEADER_H, ROW_H + HEADER_H);
                }
            }
            for &(y, line) in lines.iter().filter(|(y, l)| view.is_visible(*y, height(l))) {
                let at = Rect { x: view.rect.x, y: view.screen_y(y), w: view.rect.w, h: height(&line) };
                match line {
                    Line::Letter(c) => header(ui, at, c),
                    Line::Contact(contact) => {
                        let on = Some(contact.file.as_str()) == selected;
                        if let Some(e) = row(ui, view, at, contact, query, on) {
                            event = e;
                        }
                    }
                }
            }
            held_header(ui, view, &lines);
        });
    });
    event
}

fn header(ui: &mut Ui, r: Rect, letter: char) {
    let mut bytes = [0u8; 4];
    let ty = r.y + (r.h - font_height(Font::Bold)) / 2;
    ui.canvas().fill(r.x, r.y, r.w, r.h, theme::bar_bg());
    ui.canvas().text(Font::Bold, r.x + theme::CELL_PAD, ty, letter.encode_utf8(&mut bytes), theme::accent_line());
}

/// The header of the letter at the top of the view, pushed out by the next one.
fn held_header(ui: &mut Ui, view: &ScrollView, lines: &[(i32, Line)]) {
    let headers = lines.iter().filter_map(|&(y, l)| match l {
        Line::Letter(c) => Some((y, c)),
        Line::Contact(_) => None,
    });
    let Some((_, letter)) = headers.clone().take_while(|&(y, _)| y <= view.offset).last() else { return };
    let next = headers.map(|(y, _)| y).find(|&y| y > view.offset);
    let push = next.map_or(0, |y| (y - view.offset - HEADER_H).min(0));
    header(ui, Rect { x: view.rect.x, y: view.rect.y + push, w: view.rect.w, h: HEADER_H }, letter);
}

fn row(ui: &mut Ui, view: &ScrollView, r: Rect, contact: &Contact, query: &Query, on: bool) -> Option<Event> {
    let mut area = ui.area(r);
    // what lies under the held header takes no pointer
    if ui.mouse.1 < view.rect.y + HEADER_H {
        area = Default::default();
    }
    let (fill, ink) = if on && ui.focused {
        (Some(theme::accent()), theme::on_accent())
    } else if on || area.pressed {
        (Some(theme::line()), theme::fg())
    } else {
        (area.hover.then(theme::hover_bg), theme::fg())
    };
    if let Some(fill) = fill {
        ui.canvas().fill(r.x, r.y, r.w, r.h, fill);
    }
    let square = Rect { x: r.x + theme::CELL_PAD, y: r.y + (r.h - TILE) / 2, w: TILE, h: TILE };
    // a tile of the accent's own colour would vanish into the accent fill of the selected row
    if on && ui.focused {
        ui.canvas().rrect(square.x - 1, square.y - 1, TILE + 2, TILE + 2, theme::RADIUS + 1, theme::bg());
    }
    tile(ui, square, &contact.name, &contact.name, Font::Small);
    let x = square.x + TILE + theme::LABEL_GAP;
    let name = Rect { x, y: r.y, w: r.x + r.w - x - theme::CELL_PAD, h: r.h };
    let marks = query.ranges(&contact.name, false);
    draw_marked(ui, Font::Body, name, &contact.name, &marks, ink);
    if area.menu {
        let (x, y) = ui.mouse;
        Some(Event::Menu(contact.file.clone(), x, y))
    } else if area.double {
        Some(Event::Edit(contact.file.clone()))
    } else if area.clicked {
        Some(Event::Select(contact.file.clone()))
    } else {
        None
    }
}
