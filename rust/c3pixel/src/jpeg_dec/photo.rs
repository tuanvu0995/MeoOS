//! JPEG decoder for photos and pictures from the web: everything the camera path (`super::decode`) handles,
//! plus progressive files, files with one scan per component, RGB files, larger pictures, and decoding at
//! 1/2, 1/4 or 1/8 of the size.
//!
//! It is a second way in, so that a program that only shows webcam frames does not carry it. Bit reader,
//! Huffman tables, block decoding and the full-size transform are the parent module's.
//!
//! A file with everything in one scan is decoded row of blocks by row of blocks, straight into the result.
//! Any other file spreads a block over several scans, so its coefficients are kept (2 bytes each) until the
//! last scan.
//!
//! **The input is untrusted.** The size is checked against the caller's limits before memory is requested,
//! the number of scans is limited to `MAX_SCANS`, and data that ends early ends the scan at once.

use super::{be16, idct, ycbcr, Bits, Error as Base, Header};
use crate::frame::Image;
use crate::picture::{alloc_pixels, Error, Limits};
use crate::xrgb::pack;
use alloc::vec::Vec;
use scans::{Coefs, Scan};

mod scans;

/// Real progressive files have about ten scans; the format allows a few hundred.
const MAX_SCANS: usize = 100;

impl From<Base> for Error {
    fn from(e: Base) -> Error {
        match e {
            Base::Invalid => Error::Invalid,
            Base::Unsupported => Error::Unsupported,
            Base::TooLarge => Error::TooLarge,
        }
    }
}

/// How much smaller the result is than the file's picture. Sizes are rounded up.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Shrink {
    #[default]
    None = 1,
    Half = 2,
    Quarter = 4,
    Eighth = 8,
}

impl Shrink {
    /// The strongest one that still gives at least `need` pixels in both directions for a file of size `have`.
    pub fn for_size(have: (usize, usize), need: (usize, usize)) -> Shrink {
        [Shrink::Eighth, Shrink::Quarter, Shrink::Half]
            .into_iter()
            .find(|s| have.0 / *s as usize >= need.0 && have.1 / *s as usize >= need.1)
            .unwrap_or_default()
    }
}

/// Width and height of the picture at full size, from the headers only.
pub fn dimensions(data: &[u8]) -> Result<(usize, usize), Error> {
    let mut f = File::new(data)?;
    loop {
        let (marker, body) = f.segment()?;
        if f.table_or_frame(marker, body)? {
            return Ok((f.h.width, f.h.height));
        }
    }
}

pub fn decode(data: &[u8], limits: &Limits, shrink: Shrink) -> Result<Image, Error> {
    let mut f = File::new(data)?;
    let mut scans = 0;
    let mut coefs = None;
    loop {
        // After the first scan, a file that just stops is taken as it is.
        let (marker, body) = match f.segment() {
            Err(_) if scans > 0 => break,
            s => s?,
        };
        match marker {
            0xD9 => break,
            0xDA => {
                if f.h.ncomp == 0 {
                    return Err(Error::Invalid);
                }
                limits.check(f.h.width, f.h.height)?;
                if scans == 0 && !f.progressive && body.first() == Some(&(f.h.ncomp as u8)) {
                    f.h.scan_header(body)?;
                    return f.whole_scan(shrink);
                }
                if scans == MAX_SCANS {
                    return Err(Error::TooLarge);
                }
                scans += 1;
                let scan = Scan::parse(&f, body)?;
                if coefs.is_none() {
                    coefs = Some(Coefs::new(&f.h)?);
                }
                if let Some(c) = &mut coefs {
                    f.at = scan.run(&f, c)?;
                }
            }
            _ => {
                f.table_or_frame(marker, body)?;
            }
        }
    }
    match coefs {
        Some(c) => c.render(&f, shrink),
        None => Err(Error::Invalid),
    }
}

/// The file with everything its headers have said so far.
struct File<'a> {
    data: &'a [u8],
    at: usize,
    h: Header,
    progressive: bool,
    /// The components are red, green and blue instead of brightness and two colour differences.
    rgb: bool,
}

impl<'a> File<'a> {
    fn new(data: &'a [u8]) -> Result<File<'a>, Error> {
        if data.get(..2) != Some(&[0xFF, 0xD8]) {
            return Err(Error::Invalid);
        }
        Ok(File { data, at: 2, h: Header::empty(), progressive: false, rgb: false })
    }

    /// The next marker with the contents of its segment, skipping whatever is left of a scan.
    fn segment(&mut self) -> Result<(u8, &'a [u8]), Error> {
        loop {
            let rest = self.data.get(self.at..).ok_or(Error::Invalid)?;
            let i = rest.iter().position(|b| *b == 0xFF).ok_or(Error::Invalid)?;
            let marker = *rest.get(i + 1).ok_or(Error::Invalid)?;
            self.at += i + if marker == 0xFF { 1 } else { 2 };
            match marker {
                0x00 | 0x01 | 0xD0..=0xD8 | 0xFF => {}
                0xD9 => return Ok((marker, &[])),
                _ => {
                    break {
                        let len = be16(self.data.get(self.at..self.at + 2).ok_or(Error::Invalid)?);
                        if len < 2 {
                            return Err(Error::Invalid);
                        }
                        let body = self.data.get(self.at + 2..self.at + len).ok_or(Error::Invalid)?;
                        self.at += len;
                        Ok((marker, body))
                    }
                }
            }
        }
    }

    /// Take in any segment but a scan. True for the one that holds the size.
    fn table_or_frame(&mut self, marker: u8, body: &[u8]) -> Result<bool, Error> {
        match marker {
            0xC0..=0xC2 => {
                self.h.frame(body, usize::from(u16::MAX))?;
                self.progressive = marker == 0xC2;
                let ids = [self.h.comp[0].id, self.h.comp[1].id, self.h.comp[2].id];
                self.rgb |= self.h.ncomp == 3 && ids == *b"RGB";
                return Ok(true);
            }
            0xC4 => self.h.huffman(body)?,
            0xDB => self.h.quantization(body)?,
            0xDD if body.len() == 2 => self.h.restart = be16(body),
            0xD9 | 0xDA | 0xDD => return Err(Error::Invalid),
            // Lossless and arithmetic coded files.
            0xC3 | 0xC5..=0xC7 | 0xC9..=0xCF => return Err(Error::Unsupported),
            0xEE if body.len() >= 12 && body.starts_with(b"Adobe") => self.rgb = body[11] == 0,
            _ => {}
        }
        Ok(false)
    }

    fn bits(&self) -> Bits<'a> {
        Bits { data: self.data, pos: self.at, acc: 0, n: 0, real: 0, ended: false }
    }

    /// Decode a file whose only scan holds everything.
    fn whole_scan(&self, shrink: Shrink) -> Result<Image, Error> {
        let h = &self.h;
        let mut out = Output::new(self, shrink)?;
        let mut bits = self.bits();
        let mut restart = Restart::new(h.restart);
        let mut pred = [0i32; 3];
        let mut coef = [0i32; 64];
        for _ in 0..out.mcus_y {
            for mx in 0..out.mcus_x {
                if restart.due() {
                    bits.restart()?;
                    pred = [0; 3];
                }
                for (ci, c) in h.comp[..h.ncomp].iter().enumerate() {
                    let (Some(dc), Some(ac)) = (&h.dc[c.dc], &h.ac[c.ac]) else { return Err(Error::Invalid) };
                    for by in 0..c.v {
                        for bx in 0..c.h {
                            let flat = bits.block(&mut coef, &h.quant[c.quant], &mut pred[ci], dc, ac)?;
                            out.block(ci, mx * c.h + bx, by, &coef, flat);
                        }
                    }
                }
            }
            out.finish_row();
        }
        Ok(out.image)
    }
}

/// Counts the units between restart markers.
struct Restart {
    interval: usize,
    left: usize,
}

impl Restart {
    fn new(interval: usize) -> Restart {
        Restart { interval, left: interval }
    }

    /// Call before each unit: true when a marker has to come first.
    fn due(&mut self) -> bool {
        if self.interval == 0 {
            return false;
        }
        let due = self.left == 0;
        if due {
            self.left = self.interval;
        }
        self.left -= 1;
        due
    }
}

/// Collects one row of MCUs at a time and turns it into pixels.
struct Output<'f> {
    h: &'f Header,
    rgb: bool,
    image: Image,
    /// Rows of the image that are finished.
    done: usize,
    mcus_x: usize,
    mcus_y: usize,
    /// Side of a block in the result: 8, 4, 2 or 1.
    side: usize,
    hmax: usize,
    vmax: usize,
    /// Per component, the samples of the current row of MCUs.
    band: [Vec<u8>; 3],
}

impl<'f> Output<'f> {
    fn new(f: &'f File, shrink: Shrink) -> Result<Output<'f>, Error> {
        let h = &f.h;
        let (hmax, vmax) = h.max_sampling();
        let (mcus_x, mcus_y) = (h.width.div_ceil(8 * hmax), h.height.div_ceil(8 * vmax));
        let side = 8 / shrink as usize;
        let (width, height) = (h.width.div_ceil(shrink as usize), h.height.div_ceil(shrink as usize));
        let image = Image { px: alloc_pixels(width * height, 0)?, width, height };
        let mut band = [Vec::new(), Vec::new(), Vec::new()];
        for (b, c) in band.iter_mut().zip(&h.comp[..h.ncomp]) {
            b.resize(mcus_x * c.h * side * c.v * side, 0);
        }
        Ok(Output { h, rgb: f.rgb, image, done: 0, mcus_x, mcus_y, side, hmax, vmax, band })
    }

    /// Block `bx` of row `by` of the current MCU row.
    fn block(&mut self, ci: usize, bx: usize, by: usize, coef: &[i32; 64], flat: bool) {
        let s = self.side;
        let mut px = [0u8; 64];
        idct_small(coef, flat, s, &mut px);
        let stride = self.mcus_x * self.h.comp[ci].h * s;
        for (row, src) in px.chunks_exact(s).take(s).enumerate() {
            let at = (by * s + row) * stride + bx * s;
            self.band[ci][at..at + s].copy_from_slice(src);
        }
    }

    fn finish_row(&mut self) {
        let w = self.image.width;
        let rows = (self.vmax * self.side).min(self.image.height - self.done);
        let c = &self.h.comp;
        let line = |i: usize, y: usize| {
            let stride = self.mcus_x * c[i].h * self.side;
            &self.band[i][y * c[i].v / self.vmax * stride..][..stride]
        };
        let shift = |i: usize| (self.hmax / c[i].h).trailing_zeros();
        for y in 0..rows {
            let out = &mut self.image.px[(self.done + y) * w..][..w];
            if self.h.ncomp == 1 {
                out.iter_mut().zip(line(0, y)).for_each(|(o, v)| *o = u32::from(*v) * 0x0001_0101);
                continue;
            }
            let (a, b, d) = (line(0, y), line(1, y), line(2, y));
            let (sa, sb, sd) = (shift(0), shift(1), shift(2));
            let colour = if self.rgb { pack } else { ycbcr };
            for (x, o) in out.iter_mut().enumerate() {
                *o = colour(a[x >> sa], b[x >> sb], d[x >> sd]);
            }
        }
        self.done += rows;
    }
}

/// Inverse transform to `side` x `side` samples, in the first `side * side` places of `out`. The smaller sizes
/// use the lowest frequencies only, which gives the average of the pixels a sample stands for.
fn idct_small(coef: &[i32; 64], flat: bool, side: usize, out: &mut [u8; 64]) {
    if side == 8 || flat || side == 1 {
        return idct(coef, flat || side == 1, out);
    }
    // Rows are frequencies, columns are samples; the transform's own matrix, times 2^13. The matching scale of
    // the 8 x 8 coefficients is side / 8.
    const FOUR: [[i64; 4]; 4] =
        [[4096, 4096, 4096, 4096], [5352, 2217, -2217, -5352], [4096, -4096, -4096, 4096], [2217, -5352, 5352, -2217]];
    const TWO: [[i64; 4]; 2] = [[5793, 5793, 0, 0], [5793, -5793, 0, 0]];
    let m: &[[i64; 4]] = if side == 4 { &FOUR } else { &TWO };
    let drop = 26 + if side == 4 { 1 } else { 2 };
    for y in 0..side {
        let col: [i64; 4] =
            core::array::from_fn(|u| m.iter().enumerate().map(|(v, r)| i64::from(coef[v * 8 + u]) * r[y]).sum());
        for x in 0..side {
            let sum: i64 = m.iter().zip(col).map(|(r, c)| r[x] * c).sum();
            out[y * side + x] = (((sum + (1 << (drop - 1))) >> drop) + 128).clamp(0, 255) as u8;
        }
    }
}
