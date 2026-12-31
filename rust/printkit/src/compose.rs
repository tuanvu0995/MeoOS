//! One sheet as pixels: white paper, the pages in their cells and the header and footer. The preview, the PDF
//! file and, later, a printer all take their sheets from here, so what is shown is what is written.

use crate::setup::{self, Setup, BAND};
use crate::Source;
use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

/// The most pixels of one rendered page: a page at 400% is not drawn at full resolution beyond this.
const MAX_PAGE_PIXELS: i64 = 8 << 20;
const WHITE: u32 = 0x00FF_FFFF;

/// Text as coverage: `width * height` bytes, 255 where the letters are, at 96 pixels per inch.
pub struct Line {
    pub width: usize,
    pub height: usize,
    pub coverage: Vec<u8>,
}

/// What a sheet is composed with besides the pages.
pub struct Marks<'a> {
    pub title: &'a str,
    pub date: &'a str,
    /// Draws a line of text; the toolkit's fonts in the dialog.
    pub text: &'a dyn Fn(&str) -> Line,
}

pub struct Sheet {
    pub width: usize,
    pub height: usize,
    pub pixels: Vec<u32>,
}

/// The number of sheets that `selected` pages need.
pub fn sheets(setup: &Setup, selected: usize) -> usize {
    selected.div_ceil(setup.per_sheet.max(1))
}

/// Compose sheet `index` of the `selected` pages at `dpi` pixels per inch (in hundredths, so that a small preview
/// can be asked for). `None`: a page could not be drawn or there is no memory.
pub fn sheet(setup: &Setup, source: &mut dyn Source, selected: &[usize], index: usize, dpi100: u32, marks: &Marks) -> Option<Sheet> {
    let px = |cpt: i64| (cpt * i64::from(dpi100) / 720_000) as i32;
    let mut out = Sheet::blank(setup, dpi100)?;
    let width = out.width;
    let height = out.height;

    let on_sheet = selected.iter().skip(index * setup.per_sheet).take(setup.per_sheet);
    for (&page, cell) in on_sheet.zip(setup::cells(setup)) {
        let at = setup::place(setup, cell, source.size(page));
        let (x, y, w, h) = (px(at.x), px(at.y), px(at.w).max(1), px(at.h).max(1));
        // a smaller picture of a very large page, blown up
        let mut shrink = 1;
        while i64::from(w / shrink) * i64::from(h / shrink) > MAX_PAGE_PIXELS {
            shrink += 1;
        }
        let (rw, rh) = ((w / shrink).max(1), (h / shrink).max(1));
        let drawn = source.render(page, rw as u32, rh as u32)?;
        if drawn.len() != rw as usize * rh as usize {
            return None;
        }
        let clip = (px(cell.x), px(cell.y), px(cell.x + cell.w).min(width as i32), px(cell.y + cell.h).min(height as i32));
        for row in clip.1.max(y)..clip.3.min(y + h) {
            let from = ((i64::from(row - y) * i64::from(rh) / i64::from(h)) as usize) * rw as usize;
            for column in clip.0.max(x)..clip.2.min(x + w) {
                let at = (i64::from(column - x) * i64::from(rw) / i64::from(w)) as usize;
                out.pixels[row as usize * width + column as usize] = drawn[from + at] & WHITE;
            }
        }
    }

    header(&mut out, setup, marks, dpi100, index, sheets(setup, selected.len()));
    out.finish(setup);
    Some(out)
}

/// Header and footer of sheet `index` of `count`, in their bands inside the margins (4 mm in where there are
/// none).
pub(crate) fn header(out: &mut Sheet, setup: &Setup, marks: &Marks, dpi100: u32, index: usize, count: usize) {
    let px = |cpt: i64| (cpt * i64::from(dpi100) / 720_000) as i32;
    let ((sw, sh), width) = (setup.sheet(), out.width);
    let [top, bottom, left, right] = setup.margin().map(|m| m.max(setup::cpt(4)));
    let text_top = |band_top: i64| px(band_top + BAND / 6);
    let room = (px(sw - left - right)).max(1);
    if setup.title {
        out.write(&(marks.text)(marks.title), px(left), text_top(top), room * 2 / 3, dpi100, 0);
    }
    if setup.date {
        let line = (marks.text)(marks.date);
        let x = px(sw - right) - scaled(line.width, dpi100);
        out.write(&line, x, text_top(top), room, dpi100, 0);
    }
    if setup.number {
        let label: String = format!("{} / {}", index + 1, count);
        let line = (marks.text)(&label);
        let x = (width as i32 - scaled(line.width, dpi100)) / 2;
        out.write(&line, x, text_top(sh - bottom - BAND), room, dpi100, 0);
    }
}

impl Sheet {
    /// A sheet of white paper at `dpi100`; `None` without memory.
    pub(crate) fn blank(setup: &Setup, dpi100: u32) -> Option<Sheet> {
        let px = |cpt: i64| (cpt * i64::from(dpi100) / 720_000) as i32;
        let (sw, sh) = setup.sheet();
        let (width, height) = (px(sw).max(1) as usize, px(sh).max(1) as usize);
        let mut pixels = Vec::new();
        pixels.try_reserve_exact(width * height).ok()?;
        pixels.resize(width * height, WHITE);
        Some(Sheet { width, height, pixels })
    }

    /// Black and white, when that was asked for.
    pub(crate) fn finish(&mut self, setup: &Setup) {
        if !setup.gray {
            return;
        }
        for p in &mut self.pixels {
            let (r, g, b) = (*p >> 16 & 255, *p >> 8 & 255, *p & 255);
            let y = (r * 299 + g * 587 + b * 114 + 500) / 1000;
            *p = y << 16 | y << 8 | y;
        }
    }
}

/// A length of text drawn at 96 dpi, at `dpi100`.
pub(crate) fn scaled(length: usize, dpi100: u32) -> i32 {
    (length as u64 * u64::from(dpi100) / 9600) as i32
}

impl Sheet {
    /// Text in `color` at (x, y), scaled from 96 dpi, no wider than `room`. Each pixel is the mean of the text
    /// pixels it covers, so that a small preview stays readable.
    pub(crate) fn write(&mut self, line: &Line, x: i32, y: i32, room: i32, dpi100: u32, color: u32) {
        let (w, h) = (scaled(line.width, dpi100).min(room), scaled(line.height, dpi100));
        let from = |v: i32| v as u64 * 9600 / u64::from(dpi100.max(1));
        for row in 0..h {
            let (top, bottom) = (from(row) as usize, (from(row + 1) as usize).min(line.height));
            for column in 0..w {
                let (left, right) = (from(column) as usize, (from(column + 1) as usize).min(line.width));
                let (mut sum, mut count) = (0u32, 0u32);
                for sy in top..bottom.max(top + 1).min(line.height) {
                    for sx in left..right.max(left + 1).min(line.width) {
                        sum += u32::from(line.coverage[sy * line.width + sx]);
                        count += 1;
                    }
                }
                let (tx, ty) = (x + column, y + row);
                if count == 0 || tx < 0 || ty < 0 || tx >= self.width as i32 || ty >= self.height as i32 {
                    continue;
                }
                let ink = sum / count;
                let p = &mut self.pixels[ty as usize * self.width + tx as usize];
                let mix = |shift: u32| ((*p >> shift & 255) * (255 - ink) + (color >> shift & 255) * ink) / 255;
                *p = mix(16) << 16 | mix(8) << 8 | mix(0);
            }
        }
    }
}

/// The text of a line that draws nothing.
pub fn no_text(_: &str) -> Line {
    Line { width: 0, height: 0, coverage: vec![] }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::setup::{Margins, Scale};

    struct Red;
    impl Source for Red {
        fn name(&self) -> &str {
            "red"
        }
        fn pages(&self) -> usize {
            5
        }
        fn size(&self, _: usize) -> (u32, u32) {
            (59528, 84189)
        }
        fn render(&mut self, _: usize, w: u32, h: u32) -> Option<Vec<u32>> {
            Some(vec![0x00FF_0000; (w * h) as usize])
        }
    }

    fn block(_: &str) -> Line {
        Line { width: 40, height: 12, coverage: vec![255; 480] }
    }

    fn compose(setup: &Setup, selected: &[usize], index: usize) -> Sheet {
        let marks = Marks { title: "t", date: "d", text: &block };
        sheet(setup, &mut Red, selected, index, 7200, &marks).unwrap()
    }

    #[test]
    fn pages_fill_their_cells_and_margins_stay_white() {
        let s = compose(&Setup::default(), &[0], 0);
        assert_eq!((s.width, s.height), (595, 841));
        assert_eq!(s.pixels[0], 0x00FF_0000);
        let s = compose(&Setup { margins: Margins::Normal, ..Setup::default() }, &[0], 0);
        assert_eq!(s.pixels[0], WHITE);
        assert_eq!(s.pixels[420 * 595 + 297], 0x00FF_0000);
        // the second sheet of five pages at two a sheet holds pages 3 and 4
        let two = Setup { per_sheet: 2, ..Setup::default() };
        assert_eq!(sheets(&two, 5), 3);
        assert_eq!(compose(&two, &[0, 1, 2, 3, 4], 2).pixels[700 * 595 + 297], WHITE);
    }

    #[test]
    fn a_page_larger_than_the_sheet_is_cut() {
        let s = Setup { scale: Scale::Percent, percent: 400, ..Setup::default() };
        assert_eq!(compose(&s, &[0], 0).pixels[0], 0x00FF_0000);
    }

    #[test]
    fn text_and_grey() {
        let s = Setup { margins: Margins::Normal, number: true, gray: true, ..Setup::default() };
        let out = compose(&s, &[0], 0);
        let black = out.pixels.iter().filter(|&&p| p == 0).count();
        assert!(black > 200, "no page number");
        assert_eq!(out.pixels[420 * 595 + 297], 0x004C_4C4C);
    }
}
