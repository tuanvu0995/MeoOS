//! Resizing in both directions, row by row, so that only a few rows are in memory besides the decoder's own.
//! A smaller result averages all the pixels it covers, a larger one is interpolated. Integer arithmetic only.
//!
//! Only a window of the scaled picture is computed. That is what a viewer shows of a picture zoomed in, and
//! what a wallpaper shows of a picture that is wider than the screen.
//!
//! `scale` is the simpler box filter for thumbnails.

use crate::frame::{Frame, Image, Rect};
use crate::picture::{alloc_pixels, Error, Picture};
use alloc::vec;
use alloc::vec::Vec;

/// Longest side of the source and of the window, in pixels.
pub const SIDE_MAX: u32 = 16384;
/// Longest side of the scaled picture (the window is a part of it): 64 times `SIDE_MAX`.
pub const SCALED_MAX: u32 = 1 << 20;
/// Most memory for the rows that are kept, in bytes. A picture scaled with its proportions needs very little;
/// one squeezed to a fraction of its height while staying wide needs many rows at once, and is refused.
const ROWS_BYTES_MAX: usize = 32 << 20;
/// Weights are fixed-point numbers with this many bits after the point.
const FRAC: u32 = 14;

/// How one result pixel is mixed: `weights[k]` belongs to source pixel `first + k`; the sum is `1 << FRAC`.
struct Mix {
    first: usize,
    weights: Vec<u32>,
}

/// A triangle filter around the middle of scaled pixel `p`. Positions are in units of 1 / (2 * scaled) source
/// pixels, which keeps every value whole.
fn mix(src: i64, scaled: i64, p: i64) -> Mix {
    let unit = 2 * scaled;
    let middle = (2 * p + 1) * src;
    let reach = unit.max(2 * src);
    let first = ((middle - reach) / unit).max(0);
    let last = ((middle + reach) / unit).min(src - 1);
    let raw: Vec<i64> = (first..=last).map(|s| (reach - (s * unit + scaled - middle).abs()).max(0)).collect();
    let sum: i64 = raw.iter().sum();
    let mut weights: Vec<u32> = raw.iter().map(|w| ((w << FRAC) / sum) as u32).collect();
    let rest = (1 << FRAC) - weights.iter().sum::<u32>();
    if let Some(top) = weights.iter_mut().max() {
        *top += rest;
    }
    Mix { first: first as usize, weights }
}

fn round(v: u32) -> u32 {
    (v + (1 << (FRAC - 1))) >> FRAC
}

/// Takes the rows of a picture from top to bottom and gives the rows of the window.
pub struct Resampler {
    src_w: usize,
    alpha: bool,
    xs: Vec<Mix>,
    ys: Vec<Mix>,
    /// The last rows taken, already scaled in x, 4 channels per pixel; row `y` is at `y % rows.len()`.
    rows: Vec<Vec<u8>>,
    taken: usize,
    /// Next window row to give.
    next: usize,
    line: Vec<u32>,
}

impl Resampler {
    /// `scaled` is the size the whole picture would have; `window` is the part of it to compute. With `alpha`
    /// the top byte of a pixel is its opacity. None when the window is empty or not inside the scaled
    /// picture, a size is above the limits, or the rows to keep would be too many (`ROWS_BYTES_MAX`).
    pub fn new(src: (u32, u32), scaled: (u32, u32), window: Rect, alpha: bool) -> Option<Resampler> {
        let ok = |v: u32, max: u32| (1..=max).contains(&v);
        if !ok(src.0, SIDE_MAX) || !ok(src.1, SIDE_MAX) || !ok(scaled.0, SCALED_MAX) || !ok(scaled.1, SCALED_MAX) {
            return None;
        }
        if window.is_empty() || window.w > SIDE_MAX as i32 || window.h > SIDE_MAX as i32 {
            return None;
        }
        if window.clip_to(scaled.0 as i32, scaled.1 as i32) != Some(window) {
            return None;
        }
        let axis = |src: u32, scaled: u32, from: i32, len: i32| -> Vec<Mix> {
            (from..from + len).map(|p| mix(i64::from(src), i64::from(scaled), i64::from(p))).collect()
        };
        let xs = axis(src.0, scaled.0, window.x, window.w);
        let ys = axis(src.1, scaled.1, window.y, window.h);
        let keep = ys.iter().map(|m| m.weights.len()).max().unwrap_or(1);
        let w = window.w as usize;
        if keep * w * 4 > ROWS_BYTES_MAX {
            return None;
        }
        Some(Resampler {
            src_w: src.0 as usize,
            alpha,
            xs,
            ys,
            rows: vec![vec![0; w * 4]; keep],
            taken: 0,
            next: 0,
            line: vec![0; w],
        })
    }

    /// The first source row that matters. Rows above it may be left out by calling `skip_to`.
    pub fn first_row(&self) -> usize {
        self.ys[0].first
    }

    /// Continue as if the rows above `y` had been pushed. Has no effect once a row above `first_row` is not
    /// the next one.
    pub fn skip_to(&mut self, y: usize) {
        if y <= self.first_row() {
            self.taken = self.taken.max(y);
        }
    }

    /// Take the next row of the picture and pass every window row that is now complete to `out`, as (row
    /// number in the window, pixels). A row of the wrong length is refused.
    pub fn push(&mut self, row: &[u32], mut out: impl FnMut(usize, &[u32])) -> bool {
        if row.len() != self.src_w {
            return false;
        }
        if self.taken >= self.first_row() && !self.done() {
            let slot = self.taken % self.rows.len();
            for (m, px) in self.xs.iter().zip(self.rows[slot].chunks_exact_mut(4)) {
                // Colour counts by its opacity, so that invisible pixels do not bleed into visible ones.
                let mut sum = [0u32; 4];
                for (&p, &w) in row[m.first..].iter().zip(&m.weights) {
                    let a = if self.alpha { p >> 24 } else { 255 };
                    for (s, shift) in sum.iter_mut().zip([16, 8, 0]) {
                        let v = (p >> shift) & 0xFF;
                        *s += w * if a == 255 { v } else { (v * a + 127) / 255 };
                    }
                    sum[3] += w * a;
                }
                for (d, s) in px.iter_mut().zip(sum) {
                    *d = round(s) as u8;
                }
            }
        }
        self.taken += 1;
        while let Some(m) = self.ys.get(self.next) {
            if m.first + m.weights.len() > self.taken {
                break;
            }
            self.mix_line();
            out(self.next, &self.line);
            self.next += 1;
        }
        true
    }

    /// Every window row has been given.
    pub fn done(&self) -> bool {
        self.next == self.ys.len()
    }

    /// Fill `line` with window row `next`.
    fn mix_line(&mut self) {
        let m = &self.ys[self.next];
        for (x, px) in self.line.iter_mut().enumerate() {
            let mut sum = [0u32; 4];
            for (k, &w) in m.weights.iter().enumerate() {
                let row = &self.rows[(m.first + k) % self.rows.len()];
                for (s, &v) in sum.iter_mut().zip(&row[x * 4..x * 4 + 4]) {
                    *s += w * u32::from(v);
                }
            }
            let [r, g, b, a] = sum.map(round);
            *px = if !self.alpha {
                r << 16 | g << 8 | b
            } else if a == 0 {
                0
            } else {
                let full = |v: u32| ((v * 255 + a / 2) / a).min(255);
                a << 24 | full(r) << 16 | full(g) << 8 | full(b)
            };
        }
    }
}

/// The part `window` of `src` scaled to `scaled`. Reads only the rows it needs.
pub fn window(src: &Frame, alpha: bool, scaled: (u32, u32), window: Rect) -> Result<Image, Error> {
    let size = (u32::try_from(src.width()), u32::try_from(src.height()));
    let (Ok(sw), Ok(sh)) = size else { return Err(Error::TooLarge) };
    let mut r = Resampler::new((sw, sh), scaled, window, alpha).ok_or(Error::TooLarge)?;
    let (w, h) = (window.w as usize, window.h as usize);
    let mut px = alloc_pixels(w * h, 0)?;
    let first = r.first_row();
    r.skip_to(first);
    for y in first..src.height() {
        r.push(src.row(y), |row, line| px[row * w..(row + 1) * w].copy_from_slice(line));
        if r.done() {
            break;
        }
    }
    Ok(Image { px, width: w, height: h })
}

/// The whole picture at a new size.
pub fn resize(src: &Picture, width: u32, height: u32) -> Result<Picture, Error> {
    let all = Rect::new(0, 0, width.min(SIDE_MAX + 1) as i32, height.min(SIDE_MAX + 1) as i32);
    Ok(Picture { image: window(&src.image.frame(), src.alpha, (width, height), all)?, alpha: src.alpha })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn picture(w: usize, h: usize, f: impl Fn(usize, usize) -> u32) -> Picture {
        let px = (0..w * h).map(|i| f(i % w, i / w)).collect();
        Picture::opaque(Image::from_vec(px, w, h).unwrap())
    }

    #[test]
    fn the_same_size_is_the_same_picture() {
        let p = picture(13, 9, |x, y| (x * 7 + y * 991) as u32);
        assert_eq!(resize(&p, 13, 9).unwrap(), p);
    }

    #[test]
    fn flat_stays_flat() {
        let p = picture(37, 23, |_, _| 0x0012_3456);
        for (w, h) in [(1, 1), (5, 7), (36, 24), (100, 3), (111, 230)] {
            let r = resize(&p, w, h).unwrap();
            assert_eq!((r.width(), r.height()), (w as usize, h as usize));
            assert!(r.image.pixels().iter().all(|p| *p == 0x0012_3456), "{w} x {h}");
        }
    }

    #[test]
    fn halving_averages_and_doubling_interpolates() {
        let p = picture(8, 1, |x, _| if x < 4 { 0 } else { 0x00FF_FFFF });
        let r = resize(&p, 4, 1).unwrap();
        let v: Vec<u32> = r.image.pixels().iter().map(|p| p & 0xFF).collect();
        assert_eq!(v[0], 0);
        assert_eq!(v[3], 255);
        assert!(v[1] < 64 && v[2] > 191);
        let two = picture(2, 1, |x, _| (x as u32) * 200);
        let v = resize(&two, 8, 1).unwrap();
        assert!(v.image.pixels().windows(2).all(|w| w[0] <= w[1]));
    }

    #[test]
    fn a_window_is_cut_out_of_the_whole() {
        let p = picture(40, 30, |x, y| ((x * 6) << 16 | (y * 8) << 8 | (x + y)) as u32);
        for scaled in [(17u32, 11u32), (40, 30), (131, 97)] {
            let whole = resize(&p, scaled.0, scaled.1).unwrap();
            let r = Rect::new(scaled.0 as i32 / 3, scaled.1 as i32 / 2, 5, 4);
            let part = window(&p.image.frame(), false, scaled, r).unwrap();
            assert_eq!(part, whole.image.frame().crop(r).unwrap());
        }
    }

    #[test]
    fn invisible_colour_does_not_bleed() {
        let image = Image::from_vec(vec![0x00FF_0000, 0xFF00_00FF], 2, 1).unwrap();
        let r = resize(&Picture { image, alpha: true }, 1, 1).unwrap();
        assert_eq!(r.image.pixels(), &[0x8000_00FF]);
    }

    #[test]
    fn bad_arguments_are_refused() {
        let new = |src, scaled, w| Resampler::new(src, scaled, w, false).is_none();
        assert!(new((0, 1), (1, 1), Rect::new(0, 0, 1, 1)));
        assert!(new((1, 1), (4, 4), Rect::new(2, 0, 3, 1)));
        assert!(new((1, 1), (4, 4), Rect::new(-1, 0, 3, 1)));
        assert!(new((1, 1), (SCALED_MAX + 1, 4), Rect::new(0, 0, 3, 1)));
        assert!(new((SIDE_MAX + 1, 1), (4, 4), Rect::new(0, 0, 3, 1)));
        let p = picture(2, 2, |_, _| 0);
        assert!(resize(&p, 0, 5).is_err() && resize(&p, u32::MAX, 5).is_err());
        let mut r = Resampler::new((3, 1), (3, 1), Rect::new(0, 0, 3, 1), false).unwrap();
        assert!(!r.push(&[1, 2], |_, _| ()));
    }

    #[test]
    fn largest_scale_does_not_overflow() {
        let p = picture(300, 2, |x, _| x as u32);
        let w = window(&p.image.frame(), false, (SCALED_MAX, SCALED_MAX), Rect::new(1 << 19, 1 << 19, 8, 8)).unwrap();
        assert!(w.pixels().iter().all(|p| (149..=151).contains(p)));
    }

    #[test]
    fn a_shape_that_needs_too_much_memory_is_refused() {
        let all = |w, h| Rect::new(0, 0, w, h);
        assert!(Resampler::new((16384, 16384), (16384, 1), all(16384, 1), false).is_none());
        assert!(Resampler::new((16384, 16384), (64, 64), all(64, 64), false).is_some());
    }
}
