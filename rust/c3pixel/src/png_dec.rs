//! PNG decoder: every colour type, bit depth and interlacing of the format, as 8 bits per channel. Text,
//! colour profiles, gamma and animation are ignored.
//!
//! The decompressor is not here. PNG data is a zlib stream, and the system has one decompressor for all
//! programs (crate `archive`), so the caller passes it in as an `Unzip`; this crate stays free of
//! dependencies.
//!
//! **The input is untrusted.** The size is checked against the caller's limits before memory is requested, and
//! never more data is unpacked than that size needs.

use crate::frame::Image;
use crate::picture::{alloc_pixels, Error, Limits, Picture};
use crate::png::crc32;
use alloc::boxed::Box;
use alloc::vec;
use alloc::vec::Vec;

/// Unpacks one zlib stream.
pub trait Unzip {
    /// Fill the start of `out`; the number of bytes, 0 at the end. None when the data is damaged.
    fn read(&mut self, out: &mut [u8]) -> Option<usize>;
}

/// The compressed data of a PNG file: the contents of its IDAT chunks, joined.
pub struct Packed<'a> {
    /// The file from the next chunk on.
    rest: &'a [u8],
    /// What is left of the current chunk.
    chunk: &'a [u8],
}

impl Packed<'_> {
    /// Copy the next bytes to `out`; 0 at the end.
    pub fn read(&mut self, out: &mut [u8]) -> usize {
        while self.chunk.is_empty() {
            match next_chunk(&mut self.rest) {
                Ok((b"IDAT", body)) => self.chunk = body,
                _ => {
                    self.rest = &[];
                    return 0;
                }
            }
        }
        let n = out.len().min(self.chunk.len());
        out[..n].copy_from_slice(&self.chunk[..n]);
        self.chunk = &self.chunk[n..];
        n
    }
}

const SIGNATURE: &[u8; 8] = b"\x89PNG\r\n\x1a\n";

/// Split the first chunk off `rest`: its type and contents. The checksum must be right.
fn next_chunk<'a>(rest: &mut &'a [u8]) -> Result<(&'a [u8; 4], &'a [u8]), Error> {
    let (len, tail) = rest.split_first_chunk::<4>().ok_or(Error::Invalid)?;
    let len = u32::from_be_bytes(*len) as usize;
    let body = tail.get(..len.checked_add(4).ok_or(Error::Invalid)?).ok_or(Error::Invalid)?;
    let (crc, after) = tail[body.len()..].split_first_chunk::<4>().ok_or(Error::Invalid)?;
    if crc32(body) != u32::from_be_bytes(*crc) {
        return Err(Error::Invalid);
    }
    *rest = after;
    let (kind, data) = body.split_first_chunk::<4>().ok_or(Error::Invalid)?;
    Ok((kind, data))
}

#[derive(Clone, Copy, PartialEq)]
enum Colour {
    Grey,
    Rgb,
    Palette,
    GreyAlpha,
    Rgba,
}

struct Header {
    width: usize,
    height: usize,
    /// Bits per channel: 1, 2, 4, 8 or 16.
    depth: usize,
    colour: Colour,
    interlaced: bool,
}

impl Header {
    /// Checks the signature and reads the first chunk; `rest` is what follows.
    fn parse(data: &[u8]) -> Result<(Header, &[u8]), Error> {
        let mut rest = data.strip_prefix(SIGNATURE).ok_or(Error::Invalid)?;
        let (b"IHDR", b) = next_chunk(&mut rest)? else { return Err(Error::Invalid) };
        let &[w0, w1, w2, w3, h0, h1, h2, h3, depth, colour, 0, 0, interlace @ 0..=1] = b else {
            return Err(Error::Invalid);
        };
        let colour = match (colour, depth) {
            (0, 1 | 2 | 4 | 8 | 16) => Colour::Grey,
            (2, 8 | 16) => Colour::Rgb,
            (3, 1 | 2 | 4 | 8) => Colour::Palette,
            (4, 8 | 16) => Colour::GreyAlpha,
            (6, 8 | 16) => Colour::Rgba,
            _ => return Err(Error::Invalid),
        };
        let h = Header {
            width: u32::from_be_bytes([w0, w1, w2, w3]) as usize,
            height: u32::from_be_bytes([h0, h1, h2, h3]) as usize,
            depth: usize::from(depth),
            colour,
            interlaced: interlace == 1,
        };
        Ok((h, rest))
    }

    fn bits_per_pixel(&self) -> usize {
        self.depth
            * match self.colour {
                Colour::Grey | Colour::Palette => 1,
                Colour::GreyAlpha => 2,
                Colour::Rgb => 3,
                Colour::Rgba => 4,
            }
    }
}

/// Width and height, from the header only.
pub fn dimensions(data: &[u8]) -> Result<(usize, usize), Error> {
    let (h, _) = Header::parse(data)?;
    Ok((h.width, h.height))
}

/// Where the pixels of one pass go: every `dx`th column from `x0`, every `dy`th row from `y0`.
struct Pass {
    x0: usize,
    y0: usize,
    dx: usize,
    dy: usize,
}

const WHOLE: [Pass; 1] = [Pass { x0: 0, y0: 0, dx: 1, dy: 1 }];
const ADAM7: [Pass; 7] = [
    Pass { x0: 0, y0: 0, dx: 8, dy: 8 },
    Pass { x0: 4, y0: 0, dx: 8, dy: 8 },
    Pass { x0: 0, y0: 4, dx: 4, dy: 8 },
    Pass { x0: 2, y0: 0, dx: 4, dy: 4 },
    Pass { x0: 0, y0: 2, dx: 2, dy: 4 },
    Pass { x0: 1, y0: 0, dx: 2, dy: 2 },
    Pass { x0: 0, y0: 1, dx: 1, dy: 2 },
];

/// Turns the bytes of a row into pixels.
struct Painter {
    depth: usize,
    colour: Colour,
    /// Palette colours with their alpha.
    palette: Vec<u32>,
    /// The one grey or RGB value that is invisible, at the file's own depth.
    hidden: Option<[u16; 3]>,
}

impl Painter {
    /// Channel number `i` of a row, at the file's own depth.
    fn sample(&self, row: &[u8], i: usize) -> u16 {
        match self.depth {
            8 => u16::from(row[i]),
            16 => u16::from_be_bytes([row[2 * i], row[2 * i + 1]]),
            d => u16::from(row[i * d / 8] >> (8 - d - i * d % 8)) & ((1 << d) - 1),
        }
    }

    fn to8(&self, v: u16) -> u32 {
        match self.depth {
            16 => u32::from(v >> 8),
            d => u32::from(v) * 255 / ((1 << d) - 1),
        }
    }

    fn pixel(&self, row: &[u8], x: usize) -> Result<u32, Error> {
        let grey = |v| self.to8(v) * 0x0001_0101;
        let opacity = |v: [u16; 3]| if self.hidden == Some(v) { 0 } else { 0xFF00_0000 };
        let s = |i| self.sample(row, i);
        Ok(match self.colour {
            Colour::Grey => opacity([s(x); 3]) | grey(s(x)),
            Colour::GreyAlpha => self.to8(s(2 * x + 1)) << 24 | grey(s(2 * x)),
            Colour::Palette => *self.palette.get(usize::from(s(x))).ok_or(Error::Invalid)?,
            Colour::Rgb => {
                let v = [s(3 * x), s(3 * x + 1), s(3 * x + 2)];
                opacity(v) | self.to8(v[0]) << 16 | self.to8(v[1]) << 8 | self.to8(v[2])
            }
            Colour::Rgba => {
                let v = [s(4 * x), s(4 * x + 1), s(4 * x + 2), s(4 * x + 3)].map(|v| self.to8(v));
                v[3] << 24 | v[0] << 16 | v[1] << 8 | v[2]
            }
        })
    }
}

fn paeth(a: u8, b: u8, c: u8) -> u8 {
    let (ia, ib, ic) = (i32::from(a), i32::from(b), i32::from(c));
    let (pa, pb, pc) = ((ib - ic).abs(), (ia - ic).abs(), (ia + ib - 2 * ic).abs());
    if pa <= pb && pa <= pc {
        a
    } else if pb <= pc {
        b
    } else {
        c
    }
}

/// Undo the row filter `kind`. `bpp` is the distance to the pixel on the left in bytes.
fn unfilter(kind: u8, cur: &mut [u8], up: &[u8], bpp: usize) -> Result<(), Error> {
    match kind {
        0 => {}
        1 => (bpp..cur.len()).for_each(|i| cur[i] = cur[i].wrapping_add(cur[i - bpp])),
        2 => cur.iter_mut().zip(up).for_each(|(c, u)| *c = c.wrapping_add(*u)),
        3 | 4 => {
            for i in 0..cur.len() {
                let (left, corner) = if i >= bpp { (cur[i - bpp], up[i - bpp]) } else { (0, 0) };
                let guess = if kind == 3 {
                    ((u16::from(left) + u16::from(up[i])) / 2) as u8
                } else {
                    paeth(left, up[i], corner)
                };
                cur[i] = cur[i].wrapping_add(guess);
            }
        }
        _ => return Err(Error::Invalid),
    }
    Ok(())
}

fn fill(z: &mut dyn Unzip, mut out: &mut [u8]) -> Result<(), Error> {
    while !out.is_empty() {
        match z.read(out) {
            Some(n) if n > 0 && n <= out.len() => out = &mut out[n..],
            _ => return Err(Error::Invalid),
        }
    }
    Ok(())
}

/// Decode a file. `unzip` gets the compressed data and returns the decompressor reading from it.
pub fn decode<'a>(
    data: &'a [u8],
    limits: &Limits,
    unzip: impl FnOnce(Packed<'a>) -> Box<dyn Unzip + 'a>,
) -> Result<Picture, Error> {
    let (h, mut rest) = Header::parse(data)?;
    let pixels = limits.check(h.width, h.height)?;
    let mut paint = Painter { depth: h.depth, colour: h.colour, palette: Vec::new(), hidden: None };
    let mut alpha = matches!(h.colour, Colour::GreyAlpha | Colour::Rgba);
    // The chunks before the picture data.
    let packed = loop {
        let (kind, body) = next_chunk(&mut rest)?;
        match kind {
            b"IDAT" => break Packed { rest, chunk: body },
            b"PLTE" => {
                if body.is_empty() || body.len() % 3 != 0 || body.len() > 768 {
                    return Err(Error::Invalid);
                }
                paint.palette = body.chunks_exact(3).map(|c| u32::from_be_bytes([0xFF, c[0], c[1], c[2]])).collect();
            }
            b"tRNS" => {
                let v = |i: usize| u16::from_be_bytes([body[i], body[i + 1]]);
                match (h.colour, body.len()) {
                    (Colour::Grey, 2) => paint.hidden = Some([v(0); 3]),
                    (Colour::Rgb, 6) => paint.hidden = Some([v(0), v(2), v(4)]),
                    (Colour::Palette, n) if n <= paint.palette.len() => {
                        for (p, a) in paint.palette.iter_mut().zip(body) {
                            *p = u32::from(*a) << 24 | (*p & 0x00FF_FFFF);
                        }
                    }
                    _ => return Err(Error::Invalid),
                }
                alpha = true;
            }
            b"IEND" => return Err(Error::Invalid),
            // A capital first letter means that the picture cannot be shown without understanding the chunk.
            [b'A'..=b'Z', ..] => return Err(Error::Unsupported),
            _ => {}
        }
    };
    if h.colour == Colour::Palette && paint.palette.is_empty() {
        return Err(Error::Invalid);
    }

    let mut px = alloc_pixels(pixels, 0)?;
    let mut z = unzip(packed);
    let bits = h.bits_per_pixel();
    let bpp = bits.div_ceil(8);
    for pass in if h.interlaced { &ADAM7[..] } else { &WHOLE[..] } {
        let w = h.width.saturating_sub(pass.x0).div_ceil(pass.dx);
        if w == 0 {
            continue;
        }
        let len = (w * bits).div_ceil(8);
        let (mut cur, mut up) = (vec![0u8; len], vec![0u8; len]);
        for y in (pass.y0..h.height).step_by(pass.dy) {
            let mut kind = [0u8];
            fill(&mut *z, &mut kind)?;
            fill(&mut *z, &mut cur)?;
            unfilter(kind[0], &mut cur, &up, bpp)?;
            let row = &mut px[y * h.width..(y + 1) * h.width];
            for (x, out) in row[pass.x0..].iter_mut().step_by(pass.dx).enumerate() {
                *out = paint.pixel(&cur, x)?;
            }
            core::mem::swap(&mut cur, &mut up);
        }
    }
    if !alpha {
        px.iter_mut().for_each(|p| *p &= 0x00FF_FFFF);
    }
    Ok(Picture { image: Image { px, width: h.width, height: h.height }, alpha })
}
