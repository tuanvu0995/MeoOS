//! Small drawing helpers of the app's own layout: texts, cover pictures and figures.

use alloc::format;
use alloc::string::String;

use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::ui::theme::{self, RADIUS};
use meokit::ui::{fit_text, Rect, Ui};

pub fn rect(x: i32, y: i32, w: i32, h: i32) -> Rect {
    Rect { x, y, w, h }
}

pub fn fill(ui: &mut Ui, r: Rect, color: Color) {
    ui.canvas().fill(r.x, r.y, r.w, r.h, color);
}

/// Text cut to `w` pixels, centred in the height of a line `h` tall at `y`.
pub fn text(ui: &mut Ui, font: Font, x: i32, y: i32, w: i32, h: i32, s: &str, color: Color) {
    let shown = fit_text(font, s, w.max(0));
    ui.canvas().text(font, x, y + (h - font_height(font)) / 2, &shown, color);
}

/// Text that ends at `right`.
pub fn text_right(ui: &mut Ui, font: Font, right: i32, y: i32, h: i32, s: &str, color: Color) {
    text(ui, font, right - text_width(font, s), y, text_width(font, s), h, s, color);
}

/// The large title of an album, artist or playlist page. The large face has Latin and Vietnamese letters; a name
/// with others is shown in the bold face.
pub fn title(ui: &mut Ui, x: i32, y: i32, w: i32, h: i32, s: &str) {
    let large = |c: char| matches!(u32::from(c), 0x20..=0x7E | 0xA0..=0x17F | 0x1A0..=0x1B0 | 0x1EA0..=0x1EF9);
    let font = if s.chars().all(large) { Font::Large } else { Font::Bold };
    text(ui, font, x, y, w, h, s, theme::fg());
}

/// "3:52"; "1:02:07" from an hour on.
pub fn duration(ms: u64) -> String {
    let s = ms / 1000;
    if s >= 3600 {
        format!("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60)
    } else {
        format!("{}:{:02}", s / 60, s % 60)
    }
}

/// "1 song", "2,418 songs".
pub fn count(n: usize, noun: &str) -> String {
    let digits = format!("{n}");
    let mut out = String::new();
    for (i, c) in digits.chars().enumerate() {
        if i > 0 && (digits.len() - i) % 3 == 0 {
            out.push(',');
        }
        out.push(c);
    }
    format!("{out} {noun}{}", if n == 1 { "" } else { "s" })
}

/// The note of the Music icon inside a square of `size`, drawn from the icon's own outline (32 units).
fn note(ui: &mut Ui, x: i32, y: i32, size: i32, tenths: i32, color: Color) {
    // the outline is in 1/10 units of the 32 unit grid; `tenths` shrinks it about the middle
    let k = |v: i32| (1600 + (v - 160) * tenths) * size / 3200;
    let w = |v: i32| v * tenths * size / 3200;
    let (left, right) = (x + k(140), x + k(260));
    let span = (right - left).max(1);
    for px in left..right {
        // the beam falls from the right stem to the left one; its edges, in 1/256 of a pixel, are smoothed
        let top = (y + k(95)) * 256 - (px - left) * w(25) * 256 / span;
        smooth_column(ui, px, top, top + w(45).max(1) * 256, color);
    }
    let s = ui.canvas();
    let stem = w(25).max(1);
    s.fill(left, y + k(95), stem, w(130), color);
    s.fill(right - stem, y + k(70), stem, w(130), color);
    s.circle(x + k(120), y + k(225), w(40), color);
    s.circle(x + k(220), y + k(200), w(40), color);
}

/// A column one pixel wide from `from` to `to`, both in 1/256 of a pixel; a pixel that is covered in part gets
/// that part of the colour.
fn smooth_column(ui: &mut Ui, x: i32, from: i32, to: i32, color: Color) {
    let part = |ui: &mut Ui, y: i32, covered: i32| {
        if covered > 0 {
            let alpha = (covered.min(256) * 255 / 256) as u32;
            ui.canvas().cell(x, y, 1, 1, alpha << 24 | color & 0x00FF_FFFF);
        }
    };
    let (first, last) = (from.div_euclid(256), to.div_euclid(256));
    part(ui, first, (first + 1) * 256 - from);
    ui.canvas().fill(x, first + 1, 1, (last - first - 1).max(0), color);
    part(ui, last, to - last * 256);
}

/// Which corners of a picture are rounded.
pub mod corner {
    pub const TOP_LEFT: u8 = 1;
    pub const TOP_RIGHT: u8 = 2;
    pub const BOTTOM_LEFT: u8 = 4;
    pub const BOTTOM_RIGHT: u8 = 8;
    pub const ALL: u8 = 15;
}

/// A number that tells one album from another without its picture.
pub fn hue(name: &str) -> u32 {
    name.bytes().fold(0x811C_9DC5u32, |h, b| (h ^ u32::from(b)).wrapping_mul(0x0100_0193))
}

/// The picture of an album in a square. **Planned:** the embedded or folder picture; until then every album has
/// the tile of an album without one, in a colour of its own.
pub fn cover(ui: &mut Ui, r: Rect, hue: u32, corners: u8) {
    let color = [theme::teal(), theme::pink(), theme::yellow(), theme::blue(), theme::green()][hue as usize % 5];
    let radius = if r.w >= 32 { RADIUS } else { 2 };
    ui.canvas().rrect(r.x, r.y, r.w, r.h, radius, color);
    // the corners that are to stay square are filled again
    for (bit, x, y) in [
        (corner::TOP_LEFT, r.x, r.y),
        (corner::TOP_RIGHT, r.x + r.w - radius, r.y),
        (corner::BOTTOM_LEFT, r.x, r.y + r.h - radius),
        (corner::BOTTOM_RIGHT, r.x + r.w - radius, r.y + r.h - radius),
    ] {
        if corners & bit == 0 {
            ui.canvas().fill(x, y, radius, radius, color);
        }
    }
    note(ui, r.x, r.y, r.w, 7, theme::on_accent());
}

/// The app's icon.
pub fn app_tile(ui: &mut Ui, r: Rect) {
    meokit::appicon::draw_system(ui.canvas(), r.x, r.y, r.w, "music");
}
