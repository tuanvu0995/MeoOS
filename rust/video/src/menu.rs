//! The subtitles menu above its button: Off, the tracks, "Open file...".

use meokit::gfx::{font_height, Font};
use meokit::ui::{fit_text, theme, Pointer, Rect, Ui};
use video_core::{Choice, Subtitles};

const WIDTH: i32 = 192;
const ROW: i32 = 24;
const PAD_Y: i32 = 4;
/// The check mark, and the text after its room.
const CHECK_X: i32 = 8;
const CHECK_Y: i32 = 9;
const TEXT_X: i32 = 28;

pub enum Event {
    None,
    Choose(Choice),
    OpenFile,
    /// A press elsewhere.
    Dismiss,
}

/// Draw the menu with its lower right corner at (`right`, `bottom`). The pointer belongs to it while it is open.
pub fn show(ui: &mut Ui, subtitles: &Subtitles, right: i32, bottom: i32) -> Event {
    let separator = 2 * PAD_Y + theme::BORDER;
    let frame = 2 * theme::BORDER + 2 * PAD_Y;
    // "Off" and "Open file..." always fit; tracks that do not are left out
    let fits = ((bottom - frame - separator) / ROW - 2).max(0) as usize;
    let tracks = subtitles.labels().count().min(fits) as i32;
    let h = frame + separator + (tracks + 2) * ROW;
    let area = Rect { x: (right - WIDTH).max(0), y: bottom - h, w: WIDTH, h };
    let pointer = ui.pointer_area(Rect { x: 0, y: 0, w: ui.w, h: ui.h });

    let canvas = ui.canvas();
    canvas.fill(area.x, area.y, area.w, area.h, theme::menu_bg());
    canvas.border(area.x, area.y, area.w, area.h, 0, theme::BORDER, theme::line());
    let mut event = Event::None;
    let mut y = area.y + theme::BORDER + PAD_Y;
    let on = subtitles.choice;
    let tracks = subtitles.labels().take(tracks as usize).enumerate().map(|(i, l)| (l, Choice::Track(i)));
    for (label, choice) in core::iter::once(("Off", Choice::Off)).chain(tracks) {
        if row(ui, &area, y, label, choice == on, &pointer) {
            event = Event::Choose(choice);
        }
        y += ROW;
    }
    ui.canvas().fill(area.x, y + PAD_Y, area.w, theme::BORDER, theme::line());
    y += separator;
    if row(ui, &area, y, "Open file...", false, &pointer) {
        event = Event::OpenFile;
    }
    let inside = area.contains(pointer.x, pointer.y);
    if pointer.pressed && !inside {
        event = Event::Dismiss;
    }
    event
}

/// One row; true when it was clicked.
fn row(ui: &mut Ui, area: &Rect, y: i32, label: &str, checked: bool, pointer: &Pointer) -> bool {
    let r = Rect { x: area.x + theme::BORDER, y, w: area.w - 2 * theme::BORDER, h: ROW };
    let hot = r.contains(pointer.x, pointer.y);
    let canvas = ui.canvas();
    if hot {
        canvas.fill(r.x, r.y, r.w, r.h, theme::accent());
    }
    let ink = if hot { theme::on_accent() } else { theme::fg() };
    if checked {
        let c = if hot { ink } else { theme::accent_line() };
        let (x, y) = (r.x + CHECK_X, r.y + CHECK_Y);
        // the design's line is a little wider than one pixel: twice makes it as strong
        for _ in 0..2 {
            canvas.line(x + 3, y + 3, x + 5, y + 5, 1, c);
            canvas.line(x + 5, y + 5, x + 9, y + 1, 1, c);
        }
    }
    let text = fit_text(Font::Body, label, r.w - TEXT_X - CHECK_X);
    canvas.text(Font::Body, r.x + TEXT_X, r.y + (ROW - font_height(Font::Body)) / 2, &text, ink);
    hot && pointer.released
}
