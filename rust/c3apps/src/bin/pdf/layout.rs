//! Where the pages of a document stand in the PDF app: one under another, centred, with a gap around each. Pure
//! rules (host test: tools/test_pdflayout.rs); the drawing is in apps/pdf.rs.
//!
//! Page sizes are in hundredths of a point, as the render helper gives them. A zoom of 100% shows a point as
//! 96/72 of a pixel.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// Space between pages and beside them (`GAP`), above the first and under the last one (`TOP`), in pixels.
pub const GAP: i32 = 12;
pub const TOP: i32 = 8;
/// The side of the squares a page is drawn in, in real pixels.
pub const TILE: i32 = 512;
/// The zoom steps, in percent.
const STEPS: [i32; 12] = [25, 33, 50, 67, 75, 90, 100, 125, 150, 200, 300, 400];
pub const MIN_ZOOM: i32 = 10;
pub const MAX_ZOOM: i32 = 400;

/// Pixels per point in thousandths at `zoom` percent.
pub fn scale(zoom: i32) -> u32 {
    ((zoom * 40 + 1) / 3).max(1) as u32
}

/// The same in real pixels of a window at the interface size `percent`: what the helper is asked for.
pub fn real_scale(zoom: i32, percent: i32) -> u32 {
    ((scale(zoom) * percent as u32 + 50) / 100).max(1)
}

/// `v` pixels in real ones, rounded as the drawing library rounds.
pub fn real(v: i32, percent: i32) -> i32 {
    ((i64::from(v) * i64::from(percent) + 50).div_euclid(100)) as i32
}

/// A length of `cpt` hundredths of a point in pixels at `zoom`.
fn pixels(cpt: u32, zoom: i32) -> i32 {
    ((u64::from(cpt) * u64::from(scale(zoom)) + 50_000) / 100_000).clamp(1, 1 << 20) as i32
}

pub fn zoom_in(zoom: i32) -> i32 {
    STEPS.iter().copied().find(|&s| s > zoom).unwrap_or(MAX_ZOOM)
}

pub fn zoom_out(zoom: i32) -> i32 {
    STEPS.iter().rev().copied().find(|&s| s < zoom).unwrap_or(zoom.min(STEPS[0]))
}

/// The zoom at which the widest page fills an area `width` pixels wide.
pub fn fit_width(pages: &[(u32, u32)], width: i32) -> i32 {
    let widest = pages.iter().map(|p| p.0).max().unwrap_or(1).max(1);
    let avail = u64::from((width - 2 * GAP).max(1) as u32);
    ((avail * 7500 / u64::from(widest)) as i64).clamp(MIN_ZOOM as i64, MAX_ZOOM as i64) as i32
}

/// The pages at one zoom.
#[derive(Default)]
pub struct Layout {
    /// (top, width, height) of each page, in pixels from the top of the content.
    pub pages: Vec<(i32, i32, i32)>,
    /// The height of everything, the gaps included.
    pub height: i32,
    /// The widest page with its gaps.
    pub width: i32,
}

impl Layout {
    pub fn new(sizes: &[(u32, u32)], zoom: i32) -> Layout {
        let mut out = Layout { pages: Vec::with_capacity(sizes.len()), height: TOP, width: 0 };
        for &(w, h) in sizes {
            let (w, h) = (pixels(w, zoom), pixels(h, zoom));
            out.pages.push((out.height, w, h));
            out.height = out.height.saturating_add(h + GAP);
            out.width = out.width.max(w + 2 * GAP);
        }
        if !sizes.is_empty() {
            out.height = out.height.saturating_sub(GAP - TOP);
        }
        out
    }

    /// The same pages in real pixels at the interface size `percent`. The app scrolls in the layout it was made
    /// from and draws in this one.
    pub fn at_percent(&self, percent: i32) -> Layout {
        let px = |v| real(v, percent);
        Layout {
            pages: self.pages.iter().map(|&(top, w, h)| (px(top), px(w), px(h))).collect(),
            height: px(self.height),
            width: px(self.width),
        }
    }

    /// The left edge of page `i` in a view `view_w` wide that is moved `pan` pixels to the right.
    pub fn left(&self, i: usize, view_w: i32, pan: i32) -> i32 {
        let w = self.pages[i].1;
        if self.width <= view_w {
            (view_w - w) / 2
        } else {
            (self.width - w) / 2 - self.clamp_pan(pan, view_w)
        }
    }

    pub fn clamp_pan(&self, pan: i32, view_w: i32) -> i32 {
        pan.clamp(0, (self.width - view_w).max(0))
    }

    /// The page at the middle of a view `view_h` high at `offset`, from 0.
    pub fn current(&self, offset: i32, view_h: i32) -> usize {
        let middle = offset + view_h / 2;
        self.pages.partition_point(|p| p.0 + p.2 + GAP <= middle).min(self.pages.len().saturating_sub(1))
    }

    /// The offset that puts page `i` at the top.
    pub fn top_of(&self, i: usize) -> i32 {
        self.pages.get(i).map_or(0, |p| p.0 - TOP)
    }

    /// The squares (page, column, row) that show in a view at (`pan`, `offset`), top to bottom.
    pub fn visible(&self, offset: i32, pan: i32, view_w: i32, view_h: i32) -> Vec<(usize, i32, i32)> {
        let mut out = Vec::new();
        let first = self.pages.partition_point(|p| p.0 + p.2 <= offset);
        for (i, &(top, w, h)) in self.pages.iter().enumerate().skip(first) {
            if top >= offset + view_h {
                break;
            }
            let left = self.left(i, view_w, pan);
            let (x0, x1) = ((-left).max(0), (view_w - left).min(w));
            let (y0, y1) = ((offset - top).max(0), (offset + view_h - top).min(h));
            if x0 >= x1 || y0 >= y1 {
                continue;
            }
            for row in y0 / TILE..=(y1 - 1) / TILE {
                out.extend((x0 / TILE..=(x1 - 1) / TILE).map(|column| (i, column, row)));
            }
        }
        out
    }
}

/// The paper of a page as the status bar says it, e.g. "A4, 210 x 297 mm".
pub fn paper(size: (u32, u32)) -> String {
    const NAMES: [(&str, u32, u32); 5] =
        [("A3", 84189, 119055), ("A4", 59528, 84189), ("A5", 41953, 59528), ("Letter", 61200, 79200), ("Legal", 61200, 100800)];
    // hundredths of a point to millimetres
    let mm = |v: u32| (u64::from(v) * 254 + 36_000) / 72_000;
    let near = |a: u32, b: u32| a.abs_diff(b) <= 200;
    let (short, long) = (size.0.min(size.1), size.0.max(size.1));
    let size_mm = format!("{} x {} mm", mm(size.0), mm(size.1));
    match NAMES.iter().find(|n| near(n.1, short) && near(n.2, long)) {
        Some(n) => format!("{}, {}", n.0, size_mm),
        None => size_mm,
    }
}
