//! The control bar and its Options menu: layout, drawing and what is under the pointer. Both are drawn at any
//! place of a surface, so that the bar's own small window and the covering overlay show the same thing.

use super::{pixel, Choices, Mode, VIDEO};
use alloc::vec::Vec;
use capture_core::name::SaveTo;
use capture_core::Rect;
use meokit::gfx::{font_height, text_width, Font, Surface};
use meokit::theme;

/// Height of the bar, its 1 px border included.
pub const BAR_H: i32 = 28;
/// Gap between the bar and the bottom of the screen.
pub const BAR_GAP: i32 = 24;
pub const MENU_W: i32 = 176;

const PAD: i32 = 4; // at both ends of the bar
const GAP: i32 = 6;
const ITEM_H: i32 = 20;
const ICON: i32 = 12;
const RADIUS: i32 = 4;

/// Something of the bar or the menu that can be clicked.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Action {
    Close,
    Mode(Mode),
    /// Video (true) or a picture.
    Video(bool),
    Options,
    Capture,
    Save(SaveTo),
    Timer(u32),
}

fn text_y(y: i32, h: i32) -> i32 {
    y + (h - font_height(Font::Small)) / 2
}

fn label_width(label: &str, icon: bool, pad: i32) -> i32 {
    2 * pad + text_width(Font::Small, label) + if icon { ICON + GAP } else { 0 }
}

/// The segments: label, icon (include/icons.h) and mode.
const MODES: [(&str, &str, Mode); 3] =
    [("Screen", "screen", Mode::Screen), ("Window", "window", Mode::Window), ("Area", "full", Mode::Area)];
const KINDS: [(&str, &str, bool); 2] = [("Picture", "pic", false), ("Video", "cam", true)];
const OPTIONS: &str = "Options";
const CAPTURE: &str = "Capture";
const RECORD: &str = "Record";

/// Where everything of the bar is, relative to its top left corner.
pub struct Bar {
    pub w: i32,
    close: Rect,
    modes: [Rect; 3],
    /// Picture and video; None where the system cannot record.
    kinds: Option<[Rect; 2]>,
    pub options: Rect,
    capture: Rect,
    /// The word of the primary button.
    go: &'static str,
    /// The x of the separators.
    seps: Vec<i32>,
}

impl Bar {
    /// The bar for a picture, or for a video: the primary button is as wide as its word.
    pub fn layout(video: bool) -> Bar {
        let go = if video { RECORD } else { CAPTURE };
        let y = (BAR_H - ITEM_H) / 2;
        let mut x = PAD;
        let mut item = |w: i32, gap: i32| {
            let r = Rect::new(x, y, w, ITEM_H);
            x += w + gap;
            r
        };
        let close = item(ITEM_H, GAP);
        let s0 = item(1, GAP).x;
        // the segments of a control share their border lines
        let mode = |i: usize, gap| (label_width(MODES[i].0, true, 8), gap);
        let (a, b, c) = (mode(0, -1), mode(1, -1), mode(2, GAP));
        let modes = [item(a.0, a.1), item(b.0, b.1), item(c.0, c.1)];
        let s1 = item(1, GAP).x;
        let mut seps = alloc::vec![s0, s1];
        let kinds = VIDEO.then(|| {
            let kinds = [item(label_width(KINDS[0].0, true, 8), -1), item(label_width(KINDS[1].0, true, 8), GAP)];
            seps.push(item(1, GAP).x);
            kinds
        });
        let options = item(label_width(OPTIONS, true, 8), GAP);
        let capture = item(label_width(go, false, 10), PAD);
        Bar { w: x, close, modes, kinds, options, capture, go, seps }
    }

    /// What is at (x, y), relative to the bar.
    pub fn hit(&self, x: i32, y: i32) -> Option<Action> {
        if self.close.contains(x, y) {
            return Some(Action::Close);
        }
        if let Some(i) = self.modes.iter().position(|r| r.contains(x, y)) {
            return Some(Action::Mode(MODES[i].2));
        }
        if let Some(i) = self.kinds.and_then(|k| k.iter().position(|r| r.contains(x, y))) {
            return Some(Action::Video(KINDS[i].2));
        }
        if self.options.contains(x, y) {
            return Some(Action::Options);
        }
        self.capture.contains(x, y).then_some(Action::Capture)
    }

    /// Draw the bar with its top left corner at (ox, oy).
    pub fn draw(&self, s: &mut Surface, ox: i32, oy: i32, choices: &Choices, menu_open: bool) {
        s.rrect(ox, oy, self.w, BAR_H, RADIUS, pixel(theme::menu_bg()));
        s.border(ox, oy, self.w, BAR_H, RADIUS, 1, pixel(theme::line()));
        for &x in &self.seps {
            s.fill(ox + x, oy + (BAR_H - 16) / 2, 1, 16, pixel(theme::line()));
        }
        let at = |r: Rect| Rect::new(r.x + ox, r.y + oy, r.w, r.h);
        let c = at(self.close);
        s.icon12("close", c.x + 4, c.y + 4, pixel(theme::text2()));
        let chosen = MODES.iter().position(|m| m.2 == choices.mode).unwrap_or(0);
        let modes: Vec<_> = self.modes.iter().zip(MODES).map(|(r, m)| (at(*r), m.0, m.1)).collect();
        segments(s, &modes, chosen);
        if let Some(places) = self.kinds {
            let kinds: Vec<_> = places.iter().zip(KINDS).map(|(r, k)| (at(*r), k.0, k.1)).collect();
            segments(s, &kinds, usize::from(choices.video));
        }

        let o = at(self.options);
        s.rrect(o.x, o.y, o.w, o.h, RADIUS, pixel(if menu_open { theme::hover_bg() } else { theme::ctrl() }));
        s.border(o.x, o.y, o.w, o.h, RADIUS, 1, pixel(theme::line()));
        let tw = s.text(Font::Small, o.x + 8, text_y(o.y, o.h), OPTIONS, pixel(theme::fg()));
        s.icon12("down", o.x + 8 + tw + GAP, o.y + (o.h - ICON) / 2, pixel(theme::fg()));

        let b = at(self.capture);
        s.rrect(b.x, b.y, b.w, b.h, RADIUS, pixel(theme::accent()));
        s.text(Font::Small, b.x + 10, text_y(b.y, b.h), self.go, pixel(theme::on_accent()));
    }
}

/// A segmented control: (place, label, icon), with segment `chosen` filled with the accent.
fn segments(s: &mut Surface, items: &[(Rect, &str, &str)], chosen: usize) {
    let last = items.len() - 1;
    let (first, end) = (items[0].0, items[last].0);
    let (x, y, w, h) = (first.x, first.y, end.x + end.w - first.x, first.h);
    s.rrect(x, y, w, h, RADIUS, pixel(theme::ctrl()));
    s.border(x, y, w, h, RADIUS, 1, pixel(theme::line()));
    for (i, (r, label, icon)) in items.iter().enumerate() {
        if i > 0 {
            s.fill(r.x, r.y, 1, r.h, pixel(theme::line()));
        }
        if i == chosen {
            let radius = if i == 0 || i == last { RADIUS } else { 0 };
            s.rrect(r.x, r.y, r.w, r.h, radius, pixel(theme::accent()));
            // square again on the side that touches a neighbour
            if radius > 0 && i == 0 {
                s.fill(r.x + r.w - radius, r.y, radius, r.h, pixel(theme::accent()));
            } else if radius > 0 {
                s.fill(r.x, r.y, radius, r.h, pixel(theme::accent()));
            }
        }
        let c = pixel(if i == chosen { theme::on_accent() } else { theme::fg() });
        s.icon12(icon, r.x + 8, r.y + (r.h - ICON) / 2, c);
        s.text(Font::Small, r.x + 8 + ICON + GAP, text_y(r.y, r.h), label, c);
    }
}

enum Row {
    Head(&'static str),
    Item(&'static str, Action),
    Sep,
}

const ROWS: [Row; 8] = [
    Row::Head("Save to"),
    Row::Item("Screenshots", Action::Save(SaveTo::Screenshots)),
    Row::Item("Desktop", Action::Save(SaveTo::Desktop)),
    Row::Sep,
    Row::Head("Timer"),
    Row::Item("None", Action::Timer(0)),
    Row::Item("3 s", Action::Timer(3)),
    Row::Item("10 s", Action::Timer(10)),
];

fn row_height(r: &Row) -> i32 {
    match r {
        Row::Head(_) => 20,
        Row::Item(..) => 24,
        Row::Sep => 9,
    }
}

pub fn menu_height() -> i32 {
    ROWS.iter().map(row_height).sum::<i32>() + 8
}

/// What is at (x, y), relative to the menu.
pub fn menu_hit(x: i32, y: i32) -> Option<Action> {
    let mut top = 4;
    for r in &ROWS {
        let h = row_height(r);
        if x >= 0 && x < MENU_W && y >= top && y < top + h {
            return match r {
                Row::Item(_, a) => Some(*a),
                _ => None,
            };
        }
        top += h;
    }
    None
}

/// Draw the menu with its top left corner at (ox, oy); `frame` draws the border (a menu window has its own).
pub fn menu_draw(s: &mut Surface, ox: i32, oy: i32, choices: &Choices, frame: bool) {
    let h = menu_height();
    s.fill(ox, oy, MENU_W, h, pixel(theme::menu_bg()));
    if frame {
        s.border(ox, oy, MENU_W, h, 0, 1, pixel(theme::line()));
    }
    let mut y = oy + 4;
    for r in &ROWS {
        match r {
            Row::Head(t) => {
                s.text(Font::Small, ox + 28, text_y(y, 20), t, pixel(theme::text2()));
            }
            Row::Sep => s.fill(ox, y + 4, MENU_W, 1, pixel(theme::line())),
            Row::Item(label, action) => {
                let on = match action {
                    Action::Save(v) => *v == choices.save,
                    Action::Timer(v) => *v == choices.timer,
                    _ => false,
                };
                if on {
                    s.icon12("check", ox + 8, y + 6, pixel(theme::accent_line()));
                }
                let ty = y + (24 - font_height(Font::Body)) / 2;
                s.text(Font::Body, ox + 28, ty, label, pixel(theme::fg()));
            }
        }
        y += row_height(r);
    }
}
