//! The Info column of the viewer: what is known of the picture on screen, a line for each value. A value that
//! the file or the system does not give has no line.

use super::file::Loaded;
use alloc::format;
use alloc::string::String;
use meokit::gfx::{font_height, Font};
use meokit::settings;
use meokit::ui::{fit_text, theme, Rect, Ui};

/// The width of the column, the line at its left edge included.
pub const WIDTH: i32 = 320;
const LINE_H: i32 = 20;
const LABEL_W: i32 = 80;

/// The column in `area`, for the picture `l` in the folder `dir`; empty while there is none.
pub fn draw(ui: &mut Ui, area: Rect, l: Option<&Loaded>, dir: &str) {
    let surf = ui.canvas();
    surf.fill(area.x, area.y, area.w, area.h, theme::bg());
    surf.fill(area.x, area.y, theme::BORDER, area.h, theme::line());
    let Some(l) = l else { return };
    let x = area.x + theme::BORDER + theme::PANEL_PAD_X;
    let value_x = x + LABEL_W + theme::LABEL_GAP;
    let room = area.x + area.w - theme::PANEL_PAD_X - value_x;
    let mut y = area.y + theme::PAD_Y;
    let mut row = |label: &str, value: &str, y: &mut i32| {
        if value.is_empty() {
            return;
        }
        let text_y = *y + (LINE_H - font_height(Font::Body)) / 2;
        surf.text(Font::Body, x, text_y, label, theme::text2());
        surf.text(Font::Body, value_x, text_y, &fit_text(Font::Body, value, room), theme::fg());
        *y += LINE_H;
    };

    let size = crate::fileinfo::size_text(l.file_bytes as u64, meokit::size::short);
    row("Size", &size, &mut y);
    row("Pixels", &format!("{} x {}", l.full.0, l.full.1), &mut y);
    row("Location", dir, &mut y);
    row("Modified", &l.modified.and_then(local_time).unwrap_or_default(), &mut y);

    let d = &l.details;
    let exposure = d.exposure_line();
    let taken = [
        ("Taken", d.taken.as_str()),
        ("Camera", &d.camera),
        ("Lens", &d.lens),
        ("Exposure", &exposure),
        ("Focal", &d.focal),
        ("Position", &d.position),
    ];
    if taken.iter().all(|(_, value)| value.is_empty()) {
        return;
    }
    let line_y = y + theme::PAD_Y;
    y = line_y + theme::BORDER + theme::PAD_Y;
    for (label, value) in taken {
        row(label, value, &mut y);
    }
    ui.canvas().fill(area.x + theme::BORDER, line_y, area.w - theme::BORDER, theme::BORDER, theme::line());
}

/// The time of a file as the Info column writes the time a photo was taken, "24 Dec 2026 10:00", in the
/// system's zone. None while there is no such text.
fn local_time(seconds: u32) -> Option<String> {
    crate::fileinfo::short_time(&settings::time_text_of(seconds)?)
}
