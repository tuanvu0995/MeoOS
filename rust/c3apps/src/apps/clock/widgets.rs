//! What the tabs share: centred lines, rows of a list laid out to the design, the button bars.

use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::ui::{theme, Area, Rect, Ui};

/// The button bar at the foot of a tab: a line, then the buttons.
pub const BAR_H: i32 = theme::CTRL_H + 2 * theme::SP2 + theme::BORDER;
/// What a status bar takes at the bottom of the window.
pub const STATUS_H: i32 = theme::STATUS_H + theme::BORDER;

/// Where the next widget goes, from the top of the window.
pub fn y(ui: &mut Ui) -> i32 {
    ui.place(0, 0).y
}

/// One line across the window with `text` in its middle.
pub fn centred(ui: &mut Ui, font: Font, text: &str, color: Color) {
    let w = ui.width_available();
    let r = ui.place(w, font_height(font));
    ui.canvas()
        .text(font, r.x + (r.w - text_width(font, text)) / 2, r.y, text, color);
}

/// A line across the window.
pub fn rule(ui: &mut Ui) {
    let w = ui.width_available();
    let r = ui.place(w, theme::BORDER);
    ui.canvas().fill(r.x, r.y, r.w, r.h, theme::line());
}

/// Text in row `r` from `x` (from the row's left edge), centred on the row's height.
pub fn cell(ui: &mut Ui, r: Rect, x: i32, font: Font, text: &str, color: Color) {
    ui.canvas()
        .text(font, r.x + x, r.y + (r.h - font_height(font)) / 2, text, color);
}

/// Text in row `r` that ends `right` pixels before the row's right edge.
pub fn cell_right(ui: &mut Ui, r: Rect, right: i32, font: Font, text: &str, color: Color) {
    let x = r.w - right - text_width(font, text);
    cell(ui, r, x, font, text, color);
}

/// The next row of a list, `keep` pixels at its right end left to a control of its own. Draws its fill and
/// returns the row and what the pointer did on the rest of it.
pub fn list_row(ui: &mut Ui, selected: bool, keep: i32) -> (Rect, Area) {
    let w = ui.width_available();
    let r = ui.place(w, theme::ROW_H);
    let area = ui.area(Rect { w: r.w - keep, ..r });
    if selected {
        ui.canvas().fill(r.x, r.y, r.w, r.h, theme::accent());
    } else if area.hover {
        ui.canvas().fill(r.x, r.y, r.w, r.h, theme::hover_bg());
    }
    (r, area)
}

/// The width of each button under the large digits.
const BUTTON_W: i32 = 72;

/// Equal buttons in the middle of a line, the first one the main action if `primary`. Returns the one pressed.
/// A button with no `enabled` is drawn but cannot be pressed.
pub fn centred_buttons(ui: &mut Ui, primary: bool, buttons: &[(&str, bool)]) -> Option<usize> {
    let total = buttons.len() as i32 * (BUTTON_W + theme::SP2) - theme::SP2;
    let w = ui.width_available();
    let line = ui.place(w, theme::CTRL_H);
    let mut pressed = None;
    for (i, (label, enabled)) in buttons.iter().enumerate() {
        let x = line.x + (line.w - total) / 2 + i as i32 * (BUTTON_W + theme::SP2);
        ui.region(Rect { x, w: BUTTON_W, ..line }, |ui| {
            if ui.button_w(label, BUTTON_W, primary && i == 0, *enabled) {
                pressed = Some(i);
            }
        });
    }
    pressed
}

/// Text in the small face, made bold by drawing it a second time one pixel to the right: the system has no
/// small bold face.
pub fn cell_small_bold(ui: &mut Ui, r: Rect, x: i32, text: &str, color: Color) {
    cell(ui, r, x, Font::Small, text, color);
    cell(ui, r, x + 1, Font::Small, text, color);
}

/// The button bar whose top line is at `top`: `f` creates the buttons, left to right.
pub fn button_bar(ui: &mut Ui, top: i32, f: impl FnOnce(&mut Ui)) {
    let w = ui.w;
    ui.canvas().fill(0, top, w, theme::BORDER, theme::line());
    let r = Rect {
        x: theme::SP4,
        y: top + theme::BORDER + theme::SP2,
        w: w - 2 * theme::SP4,
        h: theme::CTRL_H,
    };
    ui.region(r, |ui| ui.row(f));
}
