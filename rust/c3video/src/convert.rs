//! Picture to screen: scaling, colour conversion and rotation in one pass, one output row at a time.
//!
//! For each output row, `Axis` tells which two source rows it lies between. They are blended, then sampled along
//! the row the same way (bilinear), which gives one line of Y, U and V each at the output's width. The colour
//! matrix then turns the three lines into pixels. When a picture is shown at less than half its size, the source
//! rows and columns in between are skipped, which is fast and can show jagged edges.
//!
//! Between the steps a sample is a number of 14 bits in an `i16`, whatever the video had, so nothing is lost for
//! 10-bit video until the last step, and the compiler can work on many samples at once.

use crate::picture::{Matrix, Picture, Plane, Samples};
use alloc::vec::Vec;

/// Bits of a sample between the steps.
const DEPTH: u32 = 14;
/// Bits of a blending weight.
const WEIGHT: u32 = 8;
/// Bits after the point in the colour factors; the one for Y, which is below 2, has one more.
const FACTOR: u32 = 13;

/// The largest size with the shape `width` x `height` inside `max_width` x `max_height`, at least 1 x 1.
pub fn fit(width: usize, height: usize, max_width: usize, max_height: usize) -> (usize, usize) {
    let (w, h, mw, mh) = (width.max(1) as u64, height.max(1) as u64, max_width as u64, max_height as u64);
    let (fw, fh) = if w * mh <= mw * h { ((w * mh + h / 2) / h, mh) } else { (mw, (h * mw + w / 2) / w) };
    (fw.max(1) as usize, fh.max(1) as usize)
}

/// Where one output position lies between two source positions.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Point {
    first: u32,
    second: u32,
    /// Share of the second, in 1/256.
    weight: i16,
}

/// The source positions for `out` output positions over `luma` luma positions. A half-size plane has `size`
/// samples; `centred` says that each of them lies in the middle between two luma positions rather than on the
/// first of the two.
fn axis(out: usize, luma: usize, size: usize, half: bool, centred: bool) -> Vec<Point> {
    // positions count in 1/65536 of a sample; the centre of output pixel i lies at (i + 1/2) * luma / out - 1/2
    const ONE: i64 = 1 << 16;
    let step = ((luma as i64) << 16) / out as i64;
    let last = size as i64 - 1;
    (0..out as i64)
        .map(|i| {
            let mut at = i * step + step / 2 - ONE / 2;
            if half {
                at = if centred { (at + ONE / 2) / 2 - ONE / 2 } else { at / 2 };
            }
            let at = at.clamp(0, last * ONE);
            let first = at >> 16;
            Point {
                first: first as u32,
                second: (first + 1).min(last) as u32,
                weight: ((at & (ONE - 1)) >> (16 - WEIGHT)) as i16,
            }
        })
        .collect()
}

/// Factors that turn Y, U and V into red, green and blue.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Factors {
    y_offset: i16,
    y: i16,
    red_v: i16,
    green_u: i16,
    green_v: i16,
    blue_u: i16,
}

impl Factors {
    fn new(matrix: Matrix, full_range: bool) -> Factors {
        // 2(1-Kr), 2(1-Kb)Kb/Kg, 2(1-Kr)Kr/Kg and 2(1-Kb) of each standard, times 10000
        let [red_v, green_u, green_v, blue_u] = match matrix {
            Matrix::Bt601 => [14020, 3441, 7141, 17720],
            Matrix::Bt709 => [15748, 1873, 4681, 18556],
            Matrix::Bt2020 => [14746, 1646, 5714, 18814],
        };
        // the narrow range has 219 steps of Y and 224 of U and V where the full one has 255
        let (y_steps, uv_steps, y_offset) = if full_range { (255, 255, 0) } else { (219, 224, 16 << (DEPTH - 8)) };
        let uv = |f: i64| ((f * 255 * (1 << FACTOR) + 5000 * uv_steps) / (10000 * uv_steps)) as i16;
        Factors {
            y_offset,
            y: ((255 * (2i64 << FACTOR) + y_steps / 2) / y_steps) as i16,
            red_v: uv(red_v),
            green_u: uv(green_u),
            green_v: uv(green_v),
            blue_u: uv(blue_u),
        }
    }
}

/// What the tables of a `Converter` were made for.
#[derive(Clone, Copy, PartialEq, Eq, Default)]
struct Shape {
    width: usize,
    height: usize,
    out_width: usize,
    out_height: usize,
    half_width: bool,
    half_height: bool,
}

/// Converts pictures, keeping its tables and line buffers from one picture to the next. Memory is reserved only
/// when a size changes.
#[derive(Default)]
pub struct Converter {
    shape: Shape,
    columns: Vec<Point>,
    chroma_columns: Vec<Point>,
    rows: Vec<Point>,
    chroma_rows: Vec<Point>,
    /// Two source rows blended into one.
    blended: Vec<i16>,
    lines: [Vec<i16>; 3],
    pixels: Vec<u32>,
}

impl Converter {
    pub fn new() -> Converter {
        Converter::default()
    }

    /// Draw `picture` into `out`, turned clockwise by `rotation` degrees (0, 90, 180 or 270; anything else counts as
    /// 0). `out` holds rows of `stride` pixels, `0x00RRGGBB`, of which `width` x `height` are filled; the size is
    /// the one after turning. Returns false and draws nothing when the picture or `out` does not hold what the
    /// sizes say.
    pub fn draw(
        &mut self, picture: &Picture, rotation: u16, out: &mut [u32], stride: usize, width: usize, height: usize,
    ) -> bool {
        let fits = height.checked_sub(1).and_then(|h| h.checked_mul(stride)).and_then(|n| n.checked_add(width));
        if width == 0 || stride < width || fits.is_none_or(|n| n > out.len()) || !picture.is_valid() {
            return false;
        }
        let sideways = matches!(rotation, 90 | 270);
        let (w, h) = if sideways { (height, width) } else { (width, height) };
        self.prepare(picture, w, h);
        let factors = Factors::new(picture.matrix, picture.full_range);
        for y in 0..h {
            self.sample(picture, y);
            let [ly, lu, lv] = &self.lines;
            match rotation {
                90 | 180 | 270 => {
                    let line = &mut self.pixels[..w];
                    colour(line, ly, lu, lv, &factors);
                    match rotation {
                        180 => {
                            let row = &mut out[(h - 1 - y) * stride..][..w];
                            row.iter_mut().rev().zip(line).for_each(|(o, p)| *o = *p);
                        }
                        90 => {
                            let column = out[h - 1 - y..].iter_mut().step_by(stride);
                            column.zip(line).for_each(|(o, p)| *o = *p);
                        }
                        _ => {
                            let column = out[y..].iter_mut().step_by(stride).take(w);
                            column.zip(line.iter().rev()).for_each(|(o, p)| *o = *p);
                        }
                    }
                }
                _ => colour(&mut out[y * stride..][..w], ly, lu, lv, &factors),
            }
        }
        true
    }

    fn prepare(&mut self, p: &Picture, out_width: usize, out_height: usize) {
        let shape = Shape {
            width: p.width,
            height: p.height,
            out_width,
            out_height,
            half_width: p.half_width,
            half_height: p.half_height,
        };
        if shape == self.shape {
            return;
        }
        let (cw, ch) = p.chroma_size();
        self.columns = axis(out_width, p.width, p.width, false, false);
        self.rows = axis(out_height, p.height, p.height, false, false);
        // the usual place of 4:2:0 samples: on the left column of the pair, between the two rows
        self.chroma_columns = axis(out_width, p.width, cw, p.half_width, false);
        self.chroma_rows = axis(out_height, p.height, ch, p.half_height, true);
        self.blended.resize(p.width, 0);
        self.pixels.resize(out_width, 0);
        for line in &mut self.lines {
            line.clear();
            line.resize(out_width, 1 << (DEPTH - 1));
        }
        self.shape = shape;
    }

    /// Fill the three lines for output row `y`.
    fn sample(&mut self, p: &Picture, y: usize) {
        let [ly, lu, lv] = &mut self.lines;
        let (cw, _) = p.chroma_size();
        let (luma, chroma) = match (self.columns.len() == p.width, p.half_width) {
            (true, true) => (Spread::Same, Spread::Double),
            (true, false) => (Spread::Same, Spread::Same),
            _ => (Spread::Any, Spread::Any),
        };
        stretch(&p.luma, &self.rows[y], p.width, (&self.columns, luma), &mut self.blended, ly);
        match &p.chroma {
            Some([u, v]) => {
                stretch(u, &self.chroma_rows[y], cw, (&self.chroma_columns, chroma), &mut self.blended, lu);
                stretch(v, &self.chroma_rows[y], cw, (&self.chroma_columns, chroma), &mut self.blended, lv);
            }
            None => {
                lu.fill(1 << (DEPTH - 1));
                lv.fill(1 << (DEPTH - 1));
            }
        }
    }
}

/// Blend two rows of a plane and sample the result at `columns`, or in the simpler way `spread` names.
fn stretch(
    plane: &Plane, row: &Point, width: usize, (columns, spread): (&[Point], Spread), blended: &mut [i16],
    out: &mut [i16],
) {
    let first = row.first as usize * plane.stride;
    let second = row.second as usize * plane.stride;
    let blended = &mut blended[..width];
    match plane.samples {
        Samples::Bits8(s) => blend(&s[first..][..width], &s[second..][..width], row.weight, 8, blended),
        Samples::Wide(s, bits) => {
            blend(&s[first..][..width], &s[second..][..width], row.weight, u32::from(bits), blended)
        }
    }
    match spread {
        Spread::Same => out.copy_from_slice(blended),
        Spread::Double => {
            // every second position lies on a sample, the others in the middle between two
            let (pairs, rest) = out.split_at_mut((width - 1) * 2);
            for ((o, &a), &b) in pairs.chunks_exact_mut(2).zip(&blended[..]).zip(&blended[1..]) {
                o[0] = a;
                o[1] = mix(a, b, 1 << (WEIGHT - 1));
            }
            rest.fill(blended[width - 1]);
        }
        Spread::Any => {
            for (o, c) in out.iter_mut().zip(columns) {
                *o = mix(blended[c.first as usize], blended[c.second as usize], c.weight);
            }
        }
    }
}

/// `a + (b - a) * weight / 256`, rounded down.
#[inline(always)]
fn mix(a: i16, b: i16, weight: i16) -> i16 {
    // samples have 14 bits and weights 8, so that both fit after these shifts
    a + high((b - a) << 1, weight << (15 - WEIGHT))
}

/// The upper half of a product. Processors do this for eight numbers at once, and the compiler finds it.
#[inline(always)]
fn high(a: i16, b: i16) -> i16 {
    ((i32::from(a) * i32::from(b)) >> 16) as i16
}

/// How a source row is spread over an output row: the two cases of a picture shown at its own size, and the rest.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Spread {
    Any,
    Same,
    Double,
}

/// Blend two rows of samples of `bits` bits and bring them to `DEPTH` bits.
fn blend<T: Copy + Into<u16>>(a: &[T], b: &[T], weight: i16, bits: u32, out: &mut [i16]) {
    let up = DEPTH - bits;
    if weight == 0 {
        for (o, &a) in out.iter_mut().zip(a) {
            *o = (a.into() << up) as i16;
        }
        return;
    }
    for ((o, &a), &b) in out.iter_mut().zip(a).zip(b) {
        *o = mix((a.into() << up) as i16, (b.into() << up) as i16, weight);
    }
}

/// The colour matrix over one line, in 16-bit steps: the products have 13 bits, 5 of them after the point.
fn colour(out: &mut [u32], y: &[i16], u: &[i16], v: &[i16], f: &Factors) {
    const DOWN: u32 = DEPTH - 8 - 1;
    const MIDDLE: i16 = 1 << (DEPTH - 1);
    let byte = |c: i16| ((c + (1 << (DOWN - 1))) >> DOWN).clamp(0, 255) as u16;
    for (((o, &y), &u), &v) in out.iter_mut().zip(y).zip(u).zip(v) {
        let y = high((y - f.y_offset) << 1, f.y);
        let (u, v) = ((u - MIDDLE) << 2, (v - MIDDLE) << 2);
        let r = byte(y + high(v, f.red_v));
        let g = byte(y - high(u, f.green_u) - high(v, f.green_v));
        let b = byte(y + high(u, f.blue_u));
        *o = u32::from(r) << 16 | u32::from(g << 8 | b);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    struct Planes {
        size: (usize, usize),
        y: Vec<u8>,
        u: Vec<u8>,
        v: Vec<u8>,
    }

    impl Planes {
        fn flat(width: usize, height: usize, yuv: [u8; 3]) -> Planes {
            let c = width.div_ceil(2) * height.div_ceil(2);
            Planes { size: (width, height), y: vec![yuv[0]; width * height], u: vec![yuv[1]; c], v: vec![yuv[2]; c] }
        }
        fn picture(&self, matrix: Matrix, full_range: bool) -> Picture<'_> {
            let plane = |s, stride| Plane { samples: Samples::Bits8(s), stride };
            let cw = self.size.0.div_ceil(2);
            Picture {
                width: self.size.0,
                height: self.size.1,
                luma: plane(&self.y, self.size.0),
                chroma: Some([plane(&self.u, cw), plane(&self.v, cw)]),
                half_width: true,
                half_height: true,
                matrix,
                full_range,
            }
        }
    }

    fn draw(p: &Picture, rotation: u16, w: usize, h: usize) -> Vec<u32> {
        let mut out = vec![0xDEAD; w * h];
        assert!(Converter::new().draw(p, rotation, &mut out, w, w, h));
        out
    }

    fn near(a: u32, b: u32) -> bool {
        [16, 8, 0].iter().all(|s| (a >> s & 255).abs_diff(b >> s & 255) <= 1) && a < 1 << 24
    }

    #[test]
    fn known_colours() {
        // from the definitions of the standards, narrow range
        let cases = [
            (Matrix::Bt601, [16, 128, 128], 0x000000),
            (Matrix::Bt601, [235, 128, 128], 0xFFFFFF),
            (Matrix::Bt601, [81, 90, 240], 0xFF0000),
            (Matrix::Bt601, [145, 54, 34], 0x00FF00),
            (Matrix::Bt601, [41, 240, 110], 0x0000FF),
            (Matrix::Bt709, [63, 102, 240], 0xFF0000),
            (Matrix::Bt709, [173, 42, 26], 0x00FF00),
            (Matrix::Bt709, [32, 240, 118], 0x0000FF),
        ];
        for (matrix, yuv, rgb) in cases {
            for p in draw(&Planes::flat(6, 4, yuv).picture(matrix, false), 0, 6, 4) {
                assert!(near(p, rgb), "{matrix:?} {yuv:?}: {p:06x}, not {rgb:06x}");
            }
        }
        let full = Planes::flat(2, 2, [255, 128, 128]);
        assert_eq!(draw(&full.picture(Matrix::Bt709, true), 0, 2, 2), [0xFFFFFF; 4]);
        // beyond the range: cut off, not wrapped
        assert_eq!(draw(&Planes::flat(2, 2, [255, 255, 255]).picture(Matrix::Bt601, false), 0, 2, 2)[0] >> 16, 255);
        assert_eq!(draw(&Planes::flat(2, 2, [0, 0, 0]).picture(Matrix::Bt601, false), 0, 2, 2)[0] & 0xFF00FF, 0);
    }

    #[test]
    fn ten_bits_look_like_eight() {
        let (y, c) = ([600u16; 16], [300u16; 4]);
        let wide = |s, stride| Plane { samples: Samples::Wide(s, 10), stride };
        let eight = Planes::flat(4, 4, [150, 75, 75]);
        let mut p = eight.picture(Matrix::Bt2020, false);
        let want = draw(&p, 0, 4, 4);
        p.luma = wide(&y, 4);
        p.chroma = Some([wide(&c, 2), wide(&c, 2)]);
        assert_eq!(draw(&p, 0, 4, 4), want);
    }

    /// A grey picture whose brightness is given per pixel, full range so that the numbers stay as they are.
    fn grey(width: usize, height: usize, y: Vec<u8>) -> Planes {
        Planes { y, ..Planes::flat(width, height, [0, 128, 128]) }
    }

    #[test]
    fn rotation() {
        let p = grey(3, 2, vec![1, 2, 3, 4, 5, 6]);
        let turned = |r, w, h| {
            let out = draw(&p.picture(Matrix::Bt601, true), r, w, h);
            out.iter().map(|p| p & 255).collect::<Vec<_>>()
        };
        assert_eq!(turned(0, 3, 2), [1, 2, 3, 4, 5, 6]);
        assert_eq!(turned(90, 2, 3), [4, 1, 5, 2, 6, 3]);
        assert_eq!(turned(180, 3, 2), [6, 5, 4, 3, 2, 1]);
        assert_eq!(turned(270, 2, 3), [3, 6, 2, 5, 1, 4]);
    }

    #[test]
    fn scaling_keeps_the_middle_and_the_order() {
        let ramp: Vec<u8> = (0..16).flat_map(|_| (0..64).map(|x| x * 4)).collect();
        let p = grey(64, 16, ramp);
        for (w, h) in [(32, 8), (128, 32), (100, 5), (1, 1), (63, 17)] {
            let out = draw(&p.picture(Matrix::Bt601, true), 0, w, h);
            for row in out.chunks(w) {
                assert!(row.windows(2).all(|p| p[0] <= p[1]), "brightness rises from left to right");
                let middle = row.iter().map(|p| p & 255).sum::<u32>() / w as u32;
                assert!((124..=128).contains(&middle), "{w}x{h}: {middle}");
            }
        }
    }

    #[test]
    fn chroma_sits_on_the_left_column() {
        // one blue-ish pair in the middle: at full size its first column has it whole, the next one half
        let mut p = Planes::flat(8, 2, [128, 128, 128]);
        p.u[2] = 228;
        let out = draw(&p.picture(Matrix::Bt601, true), 0, 8, 2);
        let blue: Vec<u32> = out[..8].iter().map(|p| (p & 255) - 128).collect();
        assert_eq!((blue[2], blue[6]), (0, 0));
        assert_eq!(blue[3], blue[5]);
        assert!(blue[4] == 127 && (85..=92).contains(&blue[3]), "{blue:?}");
    }

    #[test]
    fn wrong_sizes_are_refused() {
        let planes = Planes::flat(8, 8, [1, 2, 3]);
        let good = planes.picture(Matrix::Bt601, false);
        let mut c = Converter::new();
        let mut out = vec![7u32; 64];
        let mut draw = |p: &Picture, stride, w, h| c.draw(p, 0, &mut out, stride, w, h);
        assert!(draw(&good, 8, 8, 8));
        assert!(!draw(&good, 8, 8, 9));
        assert!(!draw(&good, 7, 8, 2));
        assert!(!draw(&good, 8, 0, 2) && !draw(&good, 8, 2, 0));
        assert!(!draw(&good, usize::MAX, 8, 3));
        assert!(!draw(&Picture { height: 9, ..good }, 8, 8, 8));
        assert!(!draw(&Picture { width: 0, ..good }, 8, 8, 8));
        assert!(!draw(&Picture { half_width: false, ..good }, 8, 8, 8));
        // odd sizes round the chroma planes up
        let odd = Planes::flat(7, 5, [90, 128, 128]);
        assert!(draw(&odd.picture(Matrix::Bt709, false), 8, 8, 8));
    }

    #[test]
    fn fitting() {
        assert_eq!(fit(1920, 1080, 1280, 800), (1280, 720));
        assert_eq!(fit(1080, 1920, 1280, 800), (450, 800));
        assert_eq!(fit(320, 180, 1280, 720), (1280, 720));
        assert_eq!(fit(10_000, 1, 100, 100), (100, 1));
        assert_eq!(fit(0, 0, 100, 50), (50, 50));
    }
}
