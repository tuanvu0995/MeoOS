//! PNG encoder: XRGB8888 in, an 8-bit RGB PNG (colour type 2, not interlaced) out; with `encode_alpha`, an
//! RGBA one (colour type 6) from pixels whose top byte is alpha.
//!
//! Each row gets the filter (None, Sub, Up or Paeth) whose output has the smallest sum of absolute values,
//! the usual heuristic, and is fed straight into the streaming compressor, so the encoder needs four rows of
//! scratch memory beside the compressor's own (see `deflate`) and the output. The file has one IDAT chunk.
//! The decoder is in `png_dec`.

use crate::deflate::Deflater;
use crate::frame::Frame;
use alloc::vec;
use alloc::vec::Vec;

/// Why a frame cannot be encoded.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// A side is longer than PNG allows (2^31 - 1), or the picture holds 4 GiB of pixel data or more.
    TooLarge,
}

const SIGNATURE: [u8; 8] = [0x89, b'P', b'N', b'G', 0x0D, 0x0A, 0x1A, 0x0A];
const CRC_TABLE: [u32; 256] = {
    let mut t = [0u32; 256];
    let mut n = 0;
    while n < 256 {
        let mut c = n as u32;
        let mut k = 0;
        while k < 8 {
            c = if c & 1 != 0 { 0xEDB8_8320 ^ (c >> 1) } else { c >> 1 };
            k += 1;
        }
        t[n] = c;
        n += 1;
    }
    t
};

/// CRC-32 as PNG uses it (the same as zlib's `crc32`).
pub fn crc32(data: &[u8]) -> u32 {
    !data.iter().fold(!0u32, |c, b| CRC_TABLE[((c ^ u32::from(*b)) & 0xFF) as usize] ^ (c >> 8))
}

/// Append a chunk whose data is written by `body`.
fn chunk(out: &mut Vec<u8>, kind: &[u8; 4], body: impl FnOnce(&mut Vec<u8>)) {
    let start = out.len();
    out.extend_from_slice(&[0; 4]);
    out.extend_from_slice(kind);
    body(out);
    let len = (out.len() - start - 8) as u32;
    out[start..start + 4].copy_from_slice(&len.to_be_bytes());
    let crc = crc32(&out[start + 4..]);
    out.extend_from_slice(&crc.to_be_bytes());
}

fn paeth(a: u8, b: u8, c: u8) -> u8 {
    let (ia, ib, ic) = (i32::from(a), i32::from(b), i32::from(c));
    let p = ia + ib - ic;
    let (pa, pb, pc) = ((p - ia).abs(), (p - ib).abs(), (p - ic).abs());
    if pa <= pb && pa <= pc {
        a
    } else if pb <= pc {
        b
    } else {
        c
    }
}

/// Filter `cur` (with the row above in `up`) with filter type `kind` into `out[1..]`; returns the sum of the
/// output bytes read as signed values, the measure the row filter is chosen by. `bpp` is bytes per pixel.
fn filter(kind: u8, bpp: usize, cur: &[u8], up: &[u8], out: &mut [u8]) -> u32 {
    out[0] = kind;
    let mut cost = 0;
    for i in 0..cur.len() {
        let left = if i >= bpp { cur[i - bpp] } else { 0 };
        let pred = match kind {
            0 => 0,
            1 => left,
            2 => up[i],
            _ => paeth(left, up[i], if i >= bpp { up[i - bpp] } else { 0 }),
        };
        let v = cur[i].wrapping_sub(pred);
        out[i + 1] = v;
        cost += u32::from(if v < 128 { v } else { v.wrapping_neg() });
    }
    cost
}

const FILTERS: [u8; 4] = [0, 1, 2, 4]; // None, Sub, Up, Paeth (Average is rarely the best on screen content)

/// Encode `frame` as a complete PNG file.
pub fn encode(frame: &Frame) -> Result<Vec<u8>, Error> {
    encode_rows(frame, 3, crate::xrgb::to_rgb8)
}

/// Encode `frame`, whose pixels are `0xAARRGGBB`, as a complete PNG file with transparency.
pub fn encode_alpha(frame: &Frame) -> Result<Vec<u8>, Error> {
    encode_rows(frame, 4, |src, dst| {
        for (p, out) in src.iter().zip(dst.chunks_exact_mut(4)) {
            out.copy_from_slice(&p.rotate_left(8).to_be_bytes());
        }
    })
}

/// `bpp` is 3 for RGB, 4 for RGBA; `to_bytes` converts a row of pixels.
fn encode_rows(frame: &Frame, bpp: usize, to_bytes: impl Fn(&[u32], &mut [u8])) -> Result<Vec<u8>, Error> {
    let (w, h) = (frame.width(), frame.height());
    let row_len = w.checked_mul(bpp).and_then(|n| n.checked_add(1)).ok_or(Error::TooLarge)?;
    let total = row_len.checked_mul(h).ok_or(Error::TooLarge)?;
    if w > 0x7FFF_FFFF || h > 0x7FFF_FFFF || total as u64 >= 1 << 32 {
        return Err(Error::TooLarge);
    }

    let mut out = Vec::new();
    out.extend_from_slice(&SIGNATURE);
    chunk(&mut out, b"IHDR", |o| {
        o.extend_from_slice(&(w as u32).to_be_bytes());
        o.extend_from_slice(&(h as u32).to_be_bytes());
        o.extend_from_slice(&[8, if bpp == 4 { 6 } else { 2 }, 0, 0, 0]); // 8 bits per channel, RGBA or RGB, deflate, adaptive filters, no interlace
    });
    chunk(&mut out, b"IDAT", |o| {
        let mut z = Deflater::new();
        let mut cur = vec![0u8; row_len - 1];
        let mut up = vec![0u8; row_len - 1];
        let mut best = vec![0u8; row_len];
        let mut trial = vec![0u8; row_len];
        for y in 0..h {
            to_bytes(frame.row(y), &mut cur);
            let mut best_cost = u32::MAX;
            for kind in FILTERS {
                let cost = filter(kind, bpp, &cur, &up, &mut trial);
                if cost < best_cost {
                    best_cost = cost;
                    core::mem::swap(&mut best, &mut trial);
                }
            }
            z.write(&best, o);
            core::mem::swap(&mut cur, &mut up);
        }
        z.finish(o);
    });
    chunk(&mut out, b"IEND", |_| {});
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::deflate::testing::{inflate, noise};

    /// Decode a PNG written by `encode`: checks the signature, chunk order, lengths and CRCs, then inflates
    /// and unfilters. Returns (width, height, pixels as XRGB) and the filter type used on each row.
    fn decode(png: &[u8]) -> (usize, usize, Vec<u32>, Vec<u8>) {
        assert_eq!(&png[..8], &SIGNATURE);
        let mut at = 8;
        let mut chunks = Vec::new();
        while at < png.len() {
            let len = u32::from_be_bytes(png[at..at + 4].try_into().unwrap()) as usize;
            let kind = &png[at + 4..at + 8];
            let data = &png[at + 8..at + 8 + len];
            let crc = u32::from_be_bytes(png[at + 8 + len..at + 12 + len].try_into().unwrap());
            assert_eq!(crc, crc32(&png[at + 4..at + 8 + len]), "crc of {:?}", core::str::from_utf8(kind));
            chunks.push((kind, data));
            at += 12 + len;
        }
        assert_eq!(at, png.len());
        let kinds: Vec<&[u8]> = chunks.iter().map(|c| c.0).collect();
        assert_eq!(kinds, [b"IHDR", b"IDAT", b"IEND"]);
        let ihdr = chunks[0].1;
        assert_eq!(ihdr.len(), 13);
        assert_eq!(&ihdr[8..], &[8, 2, 0, 0, 0]);
        assert!(chunks[2].1.is_empty());
        let w = u32::from_be_bytes(ihdr[..4].try_into().unwrap()) as usize;
        let h = u32::from_be_bytes(ihdr[4..8].try_into().unwrap()) as usize;
        let raw = inflate(chunks[1].1);
        assert_eq!(raw.len(), (w * 3 + 1) * h);
        let mut px = Vec::new();
        let mut filters = Vec::new();
        let mut up = vec![0u8; w * 3];
        for row in raw.chunks(w * 3 + 1) {
            let mut cur = vec![0u8; w * 3];
            for i in 0..w * 3 {
                let left = if i >= 3 { cur[i - 3] } else { 0 };
                let corner = if i >= 3 { up[i - 3] } else { 0 };
                let pred = match row[0] {
                    0 => 0,
                    1 => left,
                    2 => up[i],
                    3 => ((u16::from(left) + u16::from(up[i])) / 2) as u8,
                    4 => paeth(left, up[i], corner),
                    f => panic!("filter type {f}"),
                };
                cur[i] = row[i + 1].wrapping_add(pred);
            }
            px.extend(cur.chunks(3).map(|c| crate::xrgb::pack(c[0], c[1], c[2])));
            filters.push(row[0]);
            up = cur;
        }
        (w, h, px, filters)
    }

    fn round_trip(px: &[u32], w: usize, h: usize, stride: usize) -> (Vec<u8>, Vec<u8>) {
        let png = encode(&Frame::new(px, w, h, stride).unwrap()).unwrap();
        let (dw, dh, dpx, filters) = decode(&png);
        assert_eq!((dw, dh), (w, h));
        for y in 0..h {
            for x in 0..w {
                assert_eq!(dpx[y * w + x], px[y * stride + x] & 0x00FF_FFFF, "pixel {x},{y}");
            }
        }
        (png, filters)
    }

    fn noise_px(n: usize, seed: u32) -> Vec<u32> {
        noise(n * 4, seed).chunks(4).map(|c| u32::from_le_bytes(c.try_into().unwrap())).collect()
    }

    #[test]
    fn crc32_matches_the_standard_check_value() {
        assert_eq!(crc32(b"123456789"), 0xCBF4_3926);
        assert_eq!(crc32(b"IEND"), 0xAE42_6082);
    }

    #[test]
    fn one_pixel_file_is_exact() {
        let png = encode(&Frame::new(&[0xFF12_3456], 1, 1, 1).unwrap()).unwrap();
        assert_eq!(&png[..8], &SIGNATURE);
        assert_eq!(&png[8..16], &[0, 0, 0, 13, b'I', b'H', b'D', b'R']);
        assert_eq!(&png[16..29], &[0, 0, 0, 1, 0, 0, 0, 1, 8, 2, 0, 0, 0]);
        assert_eq!(&png[png.len() - 12..], &[0, 0, 0, 0, b'I', b'E', b'N', b'D', 0xAE, 0x42, 0x60, 0x82]);
        let (_, _, px, _) = decode(&png);
        assert_eq!(px, [0x0012_3456]);
    }

    #[test]
    fn noise_round_trips_with_and_without_padding() {
        let px = noise_px(61 * 47, 5);
        round_trip(&px, 61, 47, 61);
        round_trip(&px, 50, 47, 61);
        round_trip(&px, 1, 47, 61);
        round_trip(&px, 61 * 47, 1, 61 * 47);
    }

    #[test]
    fn a_flat_screen_is_tiny() {
        let px = vec![0x00F2_F2F7u32; 1280 * 800];
        let (png, _) = round_trip(&px, 1280, 800, 1280);
        // About 13 bits for every 258 equal bytes is the floor of the fixed Huffman codes.
        assert!(png.len() < 24_000, "{} bytes", png.len());
    }

    #[test]
    fn filters_follow_the_content() {
        // Rows that repeat the row above pick Up; a horizontal ramp picks Sub or Paeth. Noise has no
        // best filter; it is there to follow the ordered rows with something unrelated.
        let (w, h) = (256, 12);
        let mut px = vec![0u32; w * h];
        let texture = noise_px(w, 11);
        for y in 0..4 {
            px[y * w..(y + 1) * w].copy_from_slice(&texture);
        }
        for y in 4..8 {
            for x in 0..w {
                px[y * w + x] = crate::xrgb::pack(x as u8, (x + y * 7) as u8, (x * 2) as u8);
            }
        }
        px[8 * w..].copy_from_slice(&noise_px(4 * w, 12));
        let (_, filters) = round_trip(&px, w, h, w);
        assert_eq!(&filters[1..4], &[2, 2, 2]);
        assert!(filters[5..8].iter().all(|f| *f == 1 || *f == 4), "{filters:?}");
    }

    #[test]
    fn a_desktop_like_picture_compresses_well() {
        // Flat background, a "window" with a gradient title bar, text-like speckles: about what a screen holds.
        let (w, h) = (640, 400);
        let mut px = vec![0x0030_3040u32; w * h];
        for y in 60..340 {
            for x in 80..560 {
                px[y * w + x] = if y < 88 { crate::xrgb::pack(200 - (y - 60) as u8, 200, 210) } else { 0x00FF_FFFF };
            }
        }
        let speck = noise(4000, 21);
        for (i, s) in speck.chunks(2).enumerate() {
            let (x, y) = (100 + (usize::from(s[0]) * 7 + i) % 440, 100 + (usize::from(s[1]) + i / 9) % 220);
            px[y * w + x] = 0x0020_2020;
        }
        let (png, _) = round_trip(&px, w, h, w);
        assert!(png.len() < w * h * 3 / 20, "{} bytes", png.len());
    }
}
