//! Drawing the box: the field, the rows and the line "No results".

use alloc::string::String;

use c3apps::files_rules;
use searchcore::present::{self, size};
use searchcore::{Hit, Target};
use meokit::appicon;
use meokit::gfx::{font_height, text_width, Font};
use meokit::ui::{draw_icon, fit_text, theme, Rect, Ui};

use crate::open::Fixed;

/// Side of the icon of a row.
const ICON: i32 = 16;
/// From the side of the box to the text and the icon, and between icon and name.
const SIDE: i32 = 8;
/// The most of a row that the place on the right may take.
const PLACE_W: i32 = 200;
/// Where the rows start: under the frame line, the padding and the field, plus the space above the first row.
const FIRST_ROW: i32 = size::BORDER + 2 * size::PAD + size::FIELD;

pub fn background(ui: &mut Ui) {
    let (w, h) = (ui.w, ui.h);
    ui.canvas().fill(0, 0, w, h, theme::menu_bg());
}

pub fn field(ui: &mut Ui, text: &mut String) {
    let w = ui.w - 2 * size::PAD;
    let r = Rect { x: size::PAD, y: size::BORDER + size::PAD, w, h: size::FIELD };
    ui.region(r, |ui| {
        ui.text_input_w(text, w);
    });
}

/// The results; returns the row that was clicked.
pub fn rows(ui: &mut Ui, fixed: &Fixed, hits: &[Hit], selected: usize, home: &str) -> Option<usize> {
    let mut clicked = None;
    let mut y = FIRST_ROW;
    for (i, hit) in hits.iter().enumerate() {
        if present::split_above(hits, &fixed.entries, i) {
            let w = ui.w;
            ui.canvas().fill(0, y + size::PAD, w, 1, theme::line());
            y += size::SPLIT;
        }
        let r = Rect { x: 0, y, w: ui.w, h: size::ROW };
        if ui.area(r).clicked {
            clicked = Some(i);
        }
        row(ui, fixed, hit, r, i == selected, home);
        y += size::ROW;
    }
    clicked
}

fn row(ui: &mut Ui, fixed: &Fixed, hit: &Hit, r: Rect, chosen: bool, home: &str) {
    let surface = ui.canvas();
    if chosen {
        surface.fill(r.x, r.y, r.w, r.h, theme::accent());
    }
    let (ink, dim) = if chosen { (theme::on_accent(), theme::on_accent()) } else { (theme::fg(), theme::text2()) };
    let (x, y) = (r.x + SIDE, r.y + (r.h - ICON) / 2);
    let place = match &hit.target {
        Target::Entry(i) => match fixed.apps.get(*i) {
            Some(app) => {
                appicon::draw(surface, x, y, ICON, app.icon.as_deref(), &app.cmd, &app.name);
                String::new()
            }
            None => {
                appicon::draw(surface, x, y, ICON, appicon::builtin("prefs"), "prefs", "Settings");
                String::from("Settings")
            }
        },
        Target::File { path, folder } => {
            draw_icon(surface, c3apps::folder::icon_of(&hit.name, *folder), x, y, ICON, chosen);
            present::place(path, home)
        }
    };
    let place = fit_text(Font::Small, &place, PLACE_W);
    let place_w = text_width(Font::Small, &place);
    let right = r.x + r.w - SIDE;
    surface.text(Font::Small, right - place_w, r.y + (r.h - font_height(Font::Small)) / 2, &place, dim);
    let left = x + ICON + SIDE;
    let name = fit_text(Font::Body, &files_rules::drawn(&hit.name), right - place_w - SIDE - left);
    surface.text(Font::Body, left, r.y + (r.h - font_height(Font::Body)) / 2, &name, ink);
}

pub fn no_results(ui: &mut Ui) {
    let y = FIRST_ROW + (size::ROW - font_height(Font::Body)) / 2;
    ui.canvas().text(Font::Body, SIDE, y, "No results", theme::text2());
}
