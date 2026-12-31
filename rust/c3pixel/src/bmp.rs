//! BMP decoder: the uncompressed Windows and OS/2 forms at 1, 4, 8, 16, 24 and 32 bits per pixel, channel
//! masks, and run-length coded 4 and 8 bit pictures. BMP files that wrap a JPEG or PNG are not supported.
//!
//! **The input is untrusted**: sizes are checked against the caller's limits, every offset against the file.

use crate::frame::Image;
use crate::picture::{alloc_pixels, Error, Limits, Picture};
use alloc::vec::Vec;

fn le16(b: &[u8], at: usize) -> Result<u32, Error> {
    let s = b.get(at..at + 2).ok_or(Error::Invalid)?;
    Ok(u32::from(u16::from_le_bytes([s[0], s[1]])))
}

fn le32(b: &[u8], at: usize) -> Result<u32, Error> {
    Ok(le16(b, at)? | le16(b, at + 2)? << 16)
}

/// One colour channel inside a 16 or 32 bit pixel.
#[derive(Clone, Copy, Default)]
struct Channel {
    shift: u32,
    max: u32,
}

impl Channel {
    fn new(mask: u32) -> Result<Channel, Error> {
        let shift = if mask == 0 { 0 } else { mask.trailing_zeros() };
        let max = mask >> shift;
        // The bits of a mask must be next to each other.
        if max & max.wrapping_add(1) != 0 {
            return Err(Error::Invalid);
        }
        Ok(Channel { shift, max })
    }

    /// The channel's value as 0 to 255; 0 when the pixel has no such channel.
    fn get(self, px: u32) -> u32 {
        if self.max == 0 {
            return 0;
        }
        (u64::from(px >> self.shift & self.max) * 255 / u64::from(self.max)) as u32
    }
}

struct Header {
    width: usize,
    height: usize,
    top_down: bool,
    bits: usize,
    /// 1 for RLE8, 2 for RLE4, 0 otherwise.
    rle: u32,
    /// Red, green, blue, alpha.
    masks: [Channel; 4],
    palette: Vec<u32>,
    /// Offset of the pixels.
    pixels: usize,
}

impl Header {
    fn parse(d: &[u8]) -> Result<Header, Error> {
        if d.get(..2) != Some(b"BM") {
            return Err(Error::Invalid);
        }
        let size = le32(d, 14)? as usize;
        let old = size == 12;
        if !old && !(40..=1024).contains(&size) {
            return Err(Error::Unsupported);
        }
        let (w, h, bits, packing, colours) = if old {
            (le16(d, 18)? as i32, le16(d, 20)? as i32, le16(d, 24)?, 0, 0)
        } else {
            (le32(d, 18)? as i32, le32(d, 22)? as i32, le16(d, 28)?, le32(d, 30)?, le32(d, 46)? as usize)
        };
        if w <= 0 || h == 0 {
            return Err(Error::Invalid);
        }
        let mut masks = match bits {
            16 => [0x7C00, 0x03E0, 0x001F, 0],
            _ => [0x00FF_0000, 0xFF00, 0xFF, 0],
        };
        let rle = match (packing, bits) {
            (0, 1 | 4 | 8 | 16 | 24 | 32) => 0,
            (1, 8) | (2, 4) if h > 0 => packing,
            (3 | 6, 16 | 32) => {
                // The masks are the first fields after the 40 byte header, inside or outside a longer one.
                for (i, m) in masks.iter_mut().enumerate().take(if packing == 6 || size >= 56 { 4 } else { 3 }) {
                    *m = le32(d, 54 + 4 * i)?;
                }
                0
            }
            _ => return Err(Error::Unsupported),
        };
        let mut palette = Vec::new();
        if bits <= 8 {
            let most = 1 << bits;
            let n = if colours == 0 { most } else { colours.min(most) };
            let (at, step) = (14 + size, if old { 3 } else { 4 });
            for i in 0..n {
                match d.get(at + i * step..at + i * step + 3) {
                    Some(c) => palette.push(u32::from_be_bytes([0, c[2], c[1], c[0]])),
                    None => return Err(Error::Invalid),
                }
            }
        }
        let [r, g, b, a] = masks;
        Ok(Header {
            width: w as usize,
            height: h.unsigned_abs() as usize,
            top_down: h < 0,
            bits: bits as usize,
            rle,
            masks: [Channel::new(r)?, Channel::new(g)?, Channel::new(b)?, Channel::new(a)?],
            palette,
            pixels: le32(d, 10)? as usize,
        })
    }

    fn colour(&self, index: u8) -> u32 {
        self.palette.get(usize::from(index)).copied().unwrap_or(0)
    }
}

/// Width and height, from the header only.
pub fn dimensions(data: &[u8]) -> Result<(usize, usize), Error> {
    let h = Header::parse(data)?;
    Ok((h.width, h.height))
}

pub fn decode(data: &[u8], limits: &Limits) -> Result<Picture, Error> {
    let h = Header::parse(data)?;
    let mut px = alloc_pixels(limits.check(h.width, h.height)?, 0)?;
    let src = data.get(h.pixels..).ok_or(Error::Invalid)?;
    if h.rle != 0 {
        run_lengths(&h, src, &mut px)?;
    } else {
        let stride = (h.width * h.bits).div_ceil(32) * 4;
        for (i, out) in px.chunks_exact_mut(h.width).enumerate() {
            let y = if h.top_down { i } else { h.height - 1 - i };
            // The padding of the last row is sometimes missing.
            let used = (h.width * h.bits).div_ceil(8);
            let row = src.get(y * stride..y * stride + used).ok_or(Error::Invalid)?;
            unpack(&h, row, out);
        }
    }
    // Many writers declare an alpha channel and leave it at zero: then the picture is opaque.
    let alpha = h.masks[3].max != 0 && px.iter().any(|p| p >> 24 != 0);
    if !alpha {
        px.iter_mut().for_each(|p| *p &= 0x00FF_FFFF);
    }
    Ok(Picture { image: Image { px, width: h.width, height: h.height }, alpha })
}

fn unpack(h: &Header, row: &[u8], out: &mut [u32]) {
    let masked = |v: u32| {
        let [r, g, b, a] = h.masks.map(|c| c.get(v));
        a << 24 | r << 16 | g << 8 | b
    };
    match h.bits {
        24 => out.iter_mut().zip(row.chunks_exact(3)).for_each(|(o, c)| *o = u32::from_be_bytes([0, c[2], c[1], c[0]])),
        16 => out
            .iter_mut()
            .zip(row.chunks_exact(2))
            .for_each(|(o, c)| *o = masked(u32::from_le_bytes([c[0], c[1], 0, 0]))),
        32 => out
            .iter_mut()
            .zip(row.chunks_exact(4))
            .for_each(|(o, c)| *o = masked(u32::from_le_bytes([c[0], c[1], c[2], c[3]]))),
        n => {
            for (x, o) in out.iter_mut().enumerate() {
                let v = row[x * n / 8] >> (8 - n - x * n % 8);
                *o = h.colour(v & (0xFF >> (8 - n)));
            }
        }
    }
}

/// RLE8 and RLE4: pairs of a count and a value, or a zero and a command. Skipped pixels stay black. Runs that
/// leave the row are cut; data that ends early leaves the rest black.
fn run_lengths(h: &Header, src: &[u8], px: &mut [u32]) -> Result<(), Error> {
    let nibbles = h.rle == 2;
    let (mut x, mut y) = (0usize, 0usize); // y counts from the bottom
    let mut at = 0;
    let mut put = |x: usize, y: usize, index: u8| {
        if x < h.width {
            px[(h.height - 1 - y) * h.width + x] = h.colour(index);
        }
    };
    // Value `k` of a run whose bytes are `b`.
    let value = |b: &[u8], k: usize| match (nibbles, k % 2) {
        (false, _) => b[k % b.len()],
        (true, 0) => b[k / 2 % b.len()] >> 4,
        (true, _) => b[k / 2 % b.len()] & 15,
    };
    while y < h.height {
        let Some(&[count, arg]) = src.get(at..).and_then(|s| s.first_chunk()) else { break };
        at += 2;
        let arg_n = usize::from(arg);
        match (count, arg) {
            (0, 0) => (x, y) = (0, y + 1),
            (0, 1) => break,
            (0, 2) => {
                let Some(&[dx, dy]) = src.get(at..).and_then(|s| s.first_chunk()) else { break };
                at += 2;
                (x, y) = (x + usize::from(dx), y + usize::from(dy));
            }
            (0, _) => {
                let bytes = if nibbles { arg_n.div_ceil(2) } else { arg_n };
                let b = src.get(at..at + bytes).ok_or(Error::Invalid)?;
                (0..arg_n).for_each(|k| put(x + k, y, value(b, k)));
                x += arg_n;
                at += bytes.next_multiple_of(2);
            }
            (n, _) => {
                (0..usize::from(n)).for_each(|k| put(x + k, y, value(&[arg], k)));
                x += usize::from(n);
            }
        }
    }
    Ok(())
}
