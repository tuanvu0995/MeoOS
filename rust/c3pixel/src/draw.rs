//! Shapes drawn into a picture: lines of any width with smooth edges, arrows, outlines, and hiding an area
//! behind coarse squares.
//!
//! This is not the drawing code of the user interface (`gfx` in the apps), which fills window surfaces with
//! whole pixels. A photo is shown at any scale, so its lines need smooth edges and round ends.
//!
//! A shape is collected in a `Mask` first and painted once, so that a line crossing itself is not darker
//! there. Integer arithmetic only: positions are in 1/16 of a pixel, `SUB` to a pixel, and (0, 0) is the top
//! left corner of the first pixel.

use crate::frame::Rect;
use crate::picture::{alloc_pixels, mix, Error, Picture};
use alloc::vec::Vec;

/// Units per pixel.
pub const SUB: i32 = 16;
/// Positions outside plus or minus this are limited, in units: far outside any picture.
const FAR: i32 = 1 << 20;

/// A position in units of 1/16 pixel.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Point {
    pub x: i32,
    pub y: i32,
}

impl Point {
    pub const fn new(x: i32, y: i32) -> Point {
        Point { x, y }
    }

    /// The middle of a pixel.
    pub const fn pixel(x: i32, y: i32) -> Point {
        Point { x: x * SUB + SUB / 2, y: y * SUB + SUB / 2 }
    }

    fn limited(self) -> Point {
        Point { x: self.x.clamp(-FAR, FAR), y: self.y.clamp(-FAR, FAR) }
    }
}

/// How strongly each pixel of an area is covered, 0 to 255.
pub struct Mask {
    area: Rect,
    cover: Vec<u8>,
}

impl Mask {
    /// An empty mask over `area`. None when the area is empty, or there is no memory.
    pub fn new(area: Rect) -> Option<Mask> {
        if area.is_empty() {
            return None;
        }
        let n = (area.w as usize).checked_mul(area.h as usize)?;
        let mut cover = Vec::new();
        cover.try_reserve_exact(n).ok()?;
        cover.resize(n, 0);
        Some(Mask { area, cover })
    }

    /// From ready coverage values, row by row, such as text drawn by the user interface's font.
    pub fn from_cover(area: Rect, cover: Vec<u8>) -> Option<Mask> {
        if area.is_empty() || (area.w as usize).checked_mul(area.h as usize) != Some(cover.len()) {
            return None;
        }
        Some(Mask { area, cover })
    }

    /// Add a straight line with round ends; `width` in units.
    fn line(&mut self, a: Point, b: Point, width: i32) {
        let reach = width / 2 + SUB;
        let box_ = Rect::new(
            (a.x.min(b.x) - reach).div_euclid(SUB) - self.area.x,
            (a.y.min(b.y) - reach).div_euclid(SUB) - self.area.y,
            ((a.x - b.x).abs() + 2 * reach) / SUB + 2,
            ((a.y - b.y).abs() + 2 * reach) / SUB + 2,
        );
        let Some(r) = box_.clip_to(self.area.w, self.area.h) else { return };
        let (dx, dy) = (i64::from(b.x - a.x), i64::from(b.y - a.y));
        let len2 = dx * dx + dy * dy;
        let outer = i64::from(width / 2 + SUB / 2);
        for y in r.y..r.y + r.h {
            for x in r.x..r.x + r.w {
                let p = Point::pixel(x + self.area.x, y + self.area.y);
                let (px, py) = (i64::from(p.x - a.x), i64::from(p.y - a.y));
                let along = px * dx + py * dy;
                // The squared distance to the nearest point of the line.
                let d2 = if along <= 0 || len2 == 0 {
                    px * px + py * py
                } else if along >= len2 {
                    (px - dx).pow(2) + (py - dy).pow(2)
                } else {
                    let across = i128::from(px * dy - py * dx);
                    (across * across / i128::from(len2)) as i64
                };
                if d2 >= outer * outer {
                    continue;
                }
                let c = ((outer - d2.isqrt()) * 255 / i64::from(SUB)).clamp(0, 255) as u8;
                let at = (y * self.area.w + x) as usize;
                self.cover[at] = self.cover[at].max(c);
            }
        }
    }

    /// Paint the covered pixels. `colour` is `0x00RRGGBB`.
    pub fn paint(&self, p: &mut Picture, colour: u32) {
        let (w, h) = (p.width() as i32, p.height() as i32);
        let Some(r) = self.area.clip_to(w, h) else { return };
        for y in r.y..r.y + r.h {
            for x in r.x..r.x + r.w {
                let c = u32::from(self.cover[((y - self.area.y) * self.area.w + x - self.area.x) as usize]);
                if c == 0 {
                    continue;
                }
                let px = &mut p.image.px[(y * w + x) as usize];
                *px = if p.alpha { over(*px, colour, c) } else { mix(*px, colour, c) };
            }
        }
    }
}

/// Paint on a pixel that is itself transparent.
fn over(under: u32, colour: u32, c: u32) -> u32 {
    let below = (under >> 24) * (255 - c) / 255;
    let a = c + below;
    a << 24 | mix(under, colour, (c * 255 + a / 2) / a)
}

/// Lines from point to point, `width` in units. One point gives a dot.
pub fn polyline(p: &mut Picture, points: &[Point], width: i32, colour: u32) -> Result<(), Error> {
    strokes(p, &[points], width, colour)
}

fn strokes(p: &mut Picture, lines: &[&[Point]], width: i32, colour: u32) -> Result<(), Error> {
    let width = width.clamp(SUB, FAR / 16);
    let all = || lines.iter().flat_map(|l| l.iter()).map(|q| q.limited());
    let reach = width / 2 + SUB;
    let (Some(x0), Some(x1)) = (all().map(|q| q.x).min(), all().map(|q| q.x).max()) else { return Ok(()) };
    let (Some(y0), Some(y1)) = (all().map(|q| q.y).min(), all().map(|q| q.y).max()) else { return Ok(()) };
    let (left, top) = ((x0 - reach).div_euclid(SUB), (y0 - reach).div_euclid(SUB));
    let area = Rect::new(left, top, (x1 + reach) / SUB - left + 2, (y1 + reach) / SUB - top + 2);
    // Only the part on the picture.
    let Some(area) = area.clip_to(p.width() as i32, p.height() as i32) else { return Ok(()) };
    let mut mask = Mask::new(area).ok_or(Error::TooLarge)?;
    for l in lines {
        if let [one] = l {
            mask.line(one.limited(), one.limited(), width);
        }
        l.windows(2).for_each(|w| mask.line(w[0].limited(), w[1].limited(), width));
    }
    mask.paint(p, colour);
    Ok(())
}

/// A line with an open arrow head at `to`.
pub fn arrow(p: &mut Picture, from: Point, to: Point, width: i32, colour: u32) -> Result<(), Error> {
    let (from, to) = (from.limited(), to.limited());
    let (dx, dy) = (i64::from(from.x - to.x), i64::from(from.y - to.y));
    let len = (dx * dx + dy * dy).isqrt();
    if len == 0 {
        return polyline(p, &[to], width, colour);
    }
    // The head is five line widths long, but at most half the arrow.
    let head = (i64::from(width.clamp(SUB, FAR / 16)) * 5).min(len / 2);
    // Turned by 30 degrees to either side: cosine 0.866, sine 0.5, times 1024.
    let end = |s: i64| {
        Point::new(
            to.x + ((dx * 887 - dy * 512 * s) * head / (len * 1024)) as i32,
            to.y + ((dy * 887 + dx * 512 * s) * head / (len * 1024)) as i32,
        )
    };
    strokes(p, &[&[from, to], &[end(1), to, end(-1)]], width, colour)
}

/// The outline of the rectangle between two opposite corners.
pub fn rectangle(p: &mut Picture, a: Point, b: Point, width: i32, colour: u32) -> Result<(), Error> {
    let (c, d) = (Point::new(b.x, a.y), Point::new(a.x, b.y));
    polyline(p, &[a, c, b, d, a], width, colour)
}

/// The outline of the ellipse that fits the rectangle between two opposite corners.
pub fn ellipse(p: &mut Picture, a: Point, b: Point, width: i32, colour: u32) -> Result<(), Error> {
    const STEPS: usize = 256;
    // One step of a turn: cosine and sine of 360 / 256 degrees, times 2^30.
    const COS: i64 = 1_073_418_433;
    const SIN: i64 = 26_350_943;
    let (a, b) = (a.limited(), b.limited());
    let (cx, cy) = (i64::from(a.x + b.x), i64::from(a.y + b.y));
    let (rx, ry) = (i64::from((a.x - b.x).abs()), i64::from((a.y - b.y).abs()));
    let (mut c, mut s) = (1i64 << 30, 0i64);
    let mut points: Vec<Point> = Vec::with_capacity(STEPS + 1);
    for _ in 0..STEPS {
        // The factor two of the middle and the radius goes out together.
        points.push(Point::new(((cx + ((rx * c) >> 30)) / 2) as i32, ((cy + ((ry * s) >> 30)) / 2) as i32));
        (c, s) = ((c * COS - s * SIN) >> 30, (s * COS + c * SIN) >> 30);
    }
    points.push(points[0]);
    polyline(p, &points, width, colour)
}

/// Replace `area` by squares of `size` pixels, each in the average colour of what it covers. The squares
/// start at the area's own corner. The picture under them is gone from the result, not just covered; still,
/// large squares hide a text better than small ones.
pub fn pixelate(p: &mut Picture, area: Rect, size: u32) -> Result<(), Error> {
    let Some(r) = area.clip_to(p.width() as i32, p.height() as i32) else { return Ok(()) };
    let Some(part) = p.crop(r) else { return Ok(()) };
    let size = size.clamp(1, 4096) as usize;
    let (w, h) = (r.w as usize, r.h as usize);
    let mut line = alloc_pixels(w, 0)?;
    let stride = p.width();
    for y0 in (0..h).step_by(size) {
        let rows = y0..(y0 + size).min(h);
        for x0 in (0..w).step_by(size) {
            let cols = x0..(x0 + size).min(w);
            let mut sum = [0u64; 4];
            for y in rows.clone() {
                for px in &part.image.px[y * w..][cols.clone()] {
                    let a = if p.alpha { px >> 24 } else { 255 };
                    for (s, shift) in sum.iter_mut().zip([16, 8, 0]) {
                        *s += u64::from(((px >> shift) & 0xFF) * a);
                    }
                    sum[3] += u64::from(a);
                }
            }
            let [r, g, b, a] = sum;
            let avg = |v: u64| (v + a / 2).checked_div(a).unwrap_or(0) as u32;
            let n = (rows.len() * cols.len()) as u64;
            let top = if p.alpha { (((a + n / 2) / n) as u32) << 24 } else { 0 };
            line[cols].fill(top | avg(r) << 16 | avg(g) << 8 | avg(b));
        }
        for y in rows {
            let at = (r.y as usize + y) * stride + r.x as usize;
            p.image.px[at..at + w].copy_from_slice(&line);
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::frame::Image;
    use alloc::vec;

    fn blank(w: usize, h: usize) -> Picture {
        Picture::opaque(Image::from_vec(vec![0; w * h], w, h).unwrap())
    }

    fn at(p: &Picture, x: usize, y: usize) -> u32 {
        p.image.pixels()[y * p.width() + x]
    }

    #[test]
    fn a_line_has_the_asked_width() {
        for width in [1, 2, 3, 8] {
            let mut p = blank(40, 20);
            polyline(&mut p, &[Point::new(80, 160), Point::new(560, 160)], width * SUB, 0xFF).unwrap();
            let sum: u32 = (0..20).map(|y| at(&p, 20, y)).sum();
            assert!(sum.abs_diff(width as u32 * 255) < 20, "width {width}: {sum}");
            assert_eq!(at(&p, 0, 0), 0);
        }
    }

    #[test]
    fn a_crossing_is_not_darker_and_the_line_is_the_same_both_ways() {
        let pts = [Point::pixel(2, 2), Point::pixel(17, 11), Point::pixel(17, 2), Point::pixel(2, 11)];
        let (mut a, mut b) = (blank(20, 14), blank(20, 14));
        polyline(&mut a, &pts, 2 * SUB, 0x00FF_8000).unwrap();
        let back: Vec<Point> = pts.iter().rev().copied().collect();
        polyline(&mut b, &back, 2 * SUB, 0x00FF_8000).unwrap();
        let same = a.image.pixels().iter().zip(b.image.pixels()).all(|(p, q)| (p >> 16).abs_diff(q >> 16) <= 1);
        assert!(same);
    }

    #[test]
    fn an_ellipse_is_round_and_closed() {
        let mut p = blank(101, 101);
        ellipse(&mut p, Point::pixel(10, 10), Point::pixel(90, 90), 3 * SUB, 0xFF).unwrap();
        for (x, y) in [(10, 50), (90, 50), (50, 10), (50, 90)] {
            assert_eq!(at(&p, x, y), 0xFF, "{x} {y}");
        }
        assert_eq!(at(&p, 50, 50), 0);
        for y in 0..101 {
            for x in 0..101 {
                let d2 = (x as i64 - 50).pow(2) + (y as i64 - 50).pow(2);
                if (39 * 39 + 20..=41 * 41 - 20).contains(&d2) {
                    assert!(at(&p, x, y) > 200, "gap at {x} {y}");
                }
            }
        }
    }

    #[test]
    fn far_outside_and_absurd_values_return() {
        let mut p = blank(9, 9);
        let far = Point::new(i32::MAX, i32::MIN);
        polyline(&mut p, &[far, Point::new(i32::MIN, i32::MAX)], i32::MAX, 1).unwrap();
        arrow(&mut p, far, Point::new(0, 0), -5, 1).unwrap();
        ellipse(&mut p, far, Point::new(i32::MIN, i32::MAX), 0, 1).unwrap();
        rectangle(&mut p, far, far, 1, 1).unwrap();
        polyline(&mut p, &[], 1, 1).unwrap();
        pixelate(&mut p, Rect::new(-5, -5, 100, 100), 0).unwrap();
        pixelate(&mut p, Rect::new(50, 50, 1, 1), 5).unwrap();
    }

    #[test]
    fn squares_hold_the_average() {
        let px = (0..16).map(|i| if i % 2 == 0 { 0x0000_0000 } else { 0x0000_0064 }).collect();
        let mut p = Picture::opaque(Image::from_vec(px, 4, 4).unwrap());
        pixelate(&mut p, Rect::new(0, 0, 4, 2), 2).unwrap();
        assert_eq!(&p.image.pixels()[..8], &[50; 8]);
        assert_eq!(&p.image.pixels()[8..10], &[0, 100]);
    }

    #[test]
    fn painting_on_nothing_makes_it_visible() {
        let mut p = blank(5, 5);
        p.alpha = true;
        polyline(&mut p, &[Point::pixel(2, 2)], 3 * SUB, 0x00FF_0000).unwrap();
        assert_eq!(at(&p, 2, 2), 0xFFFF_0000);
        assert_eq!(at(&p, 0, 0), 0);
    }
}
