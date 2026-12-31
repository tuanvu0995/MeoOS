//! The film in the window, and the subtitles on it.

use alloc::string::String;
use alloc::vec::Vec;
use c3video::{fit, Converter};
use meokit::gfx::{font_height, rgb, text_width, Color, Font, Surface};
use meokit::ui::{wrap_text, Rect};
use video_core::Frame;

/// The picture as pixels of the window. It is converted again only when the picture or the size changes.
#[derive(Default)]
pub struct Screen {
    converter: Converter,
    pixels: Vec<u32>,
    size: (usize, usize),
    /// Counts the conversions: what `Surface::blit` tells pictures apart by.
    version: u32,
    /// The picture changed since the last conversion.
    pub stale: bool,
}

const BLACK: Color = rgb(0, 0, 0);

impl Screen {
    /// Draw the film as large as it fits into `area`, on black.
    pub fn draw(&mut self, canvas: &mut Surface, area: Rect, frame: Option<&Frame>, film: (u32, u32), rotation: u16) {
        let Some(frame) = frame else { return canvas.fill(area.x, area.y, area.w, area.h, BLACK) };
        // the film is made for the real pixels of the window, so that it is sharp at every interface size
        let percent = canvas.percent();
        let real = |from: i32, n: i32| ((from + n) * percent + 50) / 100 - (from * percent + 50) / 100;
        let (aw, ah) = (real(area.x, area.w), real(area.y, area.h));
        let (w, h) = fit(film.0 as usize, film.1 as usize, aw.max(1) as usize, ah.max(1) as usize);
        if self.stale || self.size != (w, h) {
            self.stale = false;
            if self.pixels.len() < w * h {
                self.pixels.clear();
                if self.pixels.try_reserve_exact(w * h).is_err() {
                    self.size = (0, 0);
                    return canvas.fill(area.x, area.y, area.w, area.h, BLACK);
                }
                self.pixels.resize(w * h, 0);
            }
            let done = self.converter.draw(&frame.picture(), rotation, &mut self.pixels, w, w, h);
            self.size = if done { (w, h) } else { (0, 0) };
            self.version = self.version.wrapping_add(1);
        }
        let (w, h) = (self.size.0 as i32, self.size.1 as i32);
        if percent != 100 {
            // the sample has the window's own size (the player may not ask for another one) and is black at the
            // start; its rows are real pixels, copied one for one
            let pixels = &self.pixels;
            return canvas.sample(area.x, area.y, area.w, area.h, percent, self.version, |s| {
                let (x, y) = (((aw - w) / 2).max(0) as usize, (ah - h) / 2);
                for (i, line) in pixels.chunks_exact(w.max(1) as usize).take(h as usize).enumerate() {
                    let row = s.row_mut(y + i as i32);
                    let n = line.len().min(row.len().saturating_sub(x));
                    if n > 0 {
                        row[x..x + n].copy_from_slice(&line[..n]);
                    }
                }
            });
        }
        // black only beside the film: the film itself covers the rest
        let (x, y) = (area.x + (area.w - w) / 2, area.y + (area.h - h) / 2);
        canvas.fill(area.x, area.y, area.w, y - area.y, BLACK);
        canvas.fill(area.x, y + h, area.w, area.y + area.h - y - h, BLACK);
        canvas.fill(area.x, y, x - area.x, h, BLACK);
        canvas.fill(x + w, y, area.x + area.w - x - w, h, BLACK);
        canvas.blit(x, y, w, h, &self.pixels, self.version);
    }
}

/// The colours of subtitles are the same in both themes: they lie on the film.
const INK: Color = rgb(0xF7, 0xF4, 0xEC);
const BOX: Color = rgb(0x14, 0x17, 0x1D);
const PAD: (i32, i32) = (8, 2);
/// From the box to the bottom of the picture or to the bar, and to the bottom of the screen in full screen.
const GAP: i32 = 12;
const FULL_GAP: i32 = 48;
/// A window at least this wide has the large letters.
const LARGE_FROM: i32 = 800;

/// Draw the lines of a subtitle in one box above `bottom`. In full screen the letters are always the large ones.
pub fn subtitle(canvas: &mut Surface, lines: &[&str], width: i32, bottom: i32, full: bool) {
    if lines.is_empty() {
        return;
    }
    let (font, row) = if full || width >= LARGE_FROM { (Font::Large, 38) } else { (Font::Body, 20) };
    let lines: Vec<String> = lines.iter().flat_map(|l| wrap_text(font, l, width - 4 * PAD.0)).collect();
    let wide = |l: &String| text_width(font, l);
    let w = lines.iter().map(wide).max().unwrap_or(0) + 2 * PAD.0;
    let h = lines.len() as i32 * row + 2 * PAD.1;
    let (x, y) = ((width - w) / 2, bottom - if full { FULL_GAP } else { GAP } - h);
    canvas.fill(x, y, w, h, BOX);
    for (i, line) in lines.iter().enumerate() {
        let (tx, ty) = ((width - wide(line)) / 2, y + PAD.1 + i as i32 * row);
        canvas.text(font, tx, ty + (row - font_height(font)) / 2, line, INK);
    }
}
