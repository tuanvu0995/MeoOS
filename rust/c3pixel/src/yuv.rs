//! YUY2 pictures, as USB webcams deliver them: conversion to XRGB8888 for the screen and to I420 for a video
//! encoder.
//!
//! YUY2 (also written YUYV) is packed 4:2:2: every pair of pixels is four bytes `Y0 U Y1 V`, so a row of
//! `width` pixels is `2 * width` bytes and `width` must be even. Rows run top to bottom.
//!
//! The colours are read as **BT.601, limited range** (Y 16 to 235, U and V 16 to 240), which is what UVC
//! webcams send for uncompressed video. Values outside that range are clamped. Integer arithmetic only.

use crate::frame::Image;
use alloc::vec;
use alloc::vec::Vec;

/// Why a YUY2 buffer was refused.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// The width or the height is zero.
    ZeroSize,
    /// The width is odd: YUY2 stores pixels in pairs.
    OddWidth,
    /// The height is odd, which I420 cannot hold (its colour rows cover two picture rows each).
    OddHeight,
    /// `stride` is less than `2 * width` bytes.
    BadStride,
    /// The source is shorter than `height` rows.
    ShortBuffer,
    /// The destination does not hold exactly `width * height` pixels.
    BadDestination,
    /// The sizes do not fit in memory arithmetic.
    TooLarge,
}

/// Borrowed YUY2 pixels: `height` rows of `2 * width` bytes, each row starting `stride` bytes after the one
/// before. The bytes between the end of a row and `stride` are never read.
#[derive(Clone, Copy)]
pub struct Yuy2<'a> {
    data: &'a [u8],
    width: usize,
    height: usize,
    stride: usize,
}

impl<'a> Yuy2<'a> {
    /// Check a buffer. The last row needs no padding.
    pub fn new(data: &'a [u8], width: usize, height: usize, stride: usize) -> Result<Yuy2<'a>, Error> {
        if width == 0 || height == 0 {
            return Err(Error::ZeroSize);
        }
        if width % 2 != 0 {
            return Err(Error::OddWidth);
        }
        let row = width.checked_mul(2).ok_or(Error::TooLarge)?;
        if stride < row {
            return Err(Error::BadStride);
        }
        let need = stride.checked_mul(height - 1).and_then(|n| n.checked_add(row)).ok_or(Error::TooLarge)?;
        if data.len() < need {
            return Err(Error::ShortBuffer);
        }
        Ok(Yuy2 { data, width, height, stride })
    }

    /// A buffer without padding between rows (`stride == 2 * width`), the usual case for a camera frame.
    pub fn packed(data: &'a [u8], width: usize, height: usize) -> Result<Yuy2<'a>, Error> {
        Yuy2::new(data, width, height, width.saturating_mul(2))
    }

    pub fn width(&self) -> usize {
        self.width
    }

    pub fn height(&self) -> usize {
        self.height
    }

    /// Row `y` (`y < height`), exactly `2 * width` bytes.
    pub fn row(&self, y: usize) -> &'a [u8] {
        &self.data[y * self.stride..y * self.stride + 2 * self.width]
    }
}

fn clamp8(v: i32) -> u32 {
    v.clamp(0, 255) as u32
}

/// One BT.601 limited-range sample as an XRGB8888 pixel.
pub fn pixel(y: u8, u: u8, v: u8) -> u32 {
    let c = 298 * (i32::from(y) - 16) + 128;
    let d = i32::from(u) - 128;
    let e = i32::from(v) - 128;
    let r = clamp8((c + 409 * e) >> 8);
    let g = clamp8((c - 100 * d - 208 * e) >> 8);
    let b = clamp8((c + 516 * d) >> 8);
    (r << 16) | (g << 8) | b
}

/// Convert into `dst`, which must hold exactly `width * height` pixels (row `y` at `y * width`). Nothing is
/// allocated, so a preview can reuse one buffer for every frame. `mirror` flips the picture left to right.
pub fn to_xrgb_into(src: &Yuy2, mirror: bool, dst: &mut [u32]) -> Result<(), Error> {
    let w = src.width;
    if w.checked_mul(src.height) != Some(dst.len()) {
        return Err(Error::BadDestination);
    }
    for (y, out) in dst.chunks_exact_mut(w).enumerate() {
        let pairs = src.row(y).chunks_exact(4);
        if mirror {
            for (q, o) in pairs.zip(out.rchunks_exact_mut(2)) {
                o[1] = pixel(q[0], q[1], q[3]);
                o[0] = pixel(q[2], q[1], q[3]);
            }
        } else {
            for (q, o) in pairs.zip(out.chunks_exact_mut(2)) {
                o[0] = pixel(q[0], q[1], q[3]);
                o[1] = pixel(q[2], q[1], q[3]);
            }
        }
    }
    Ok(())
}

/// Convert to a new XRGB8888 picture. `mirror` flips it left to right.
pub fn to_xrgb(src: &Yuy2, mirror: bool) -> Result<Image, Error> {
    let n = src.width.checked_mul(src.height).ok_or(Error::TooLarge)?;
    let mut px = vec![0u32; n];
    to_xrgb_into(src, mirror, &mut px)?;
    Ok(Image { px, width: src.width, height: src.height })
}

/// A planar 4:2:0 picture: a full-size `y` plane, then `u` and `v` planes of half the width and half the
/// height. Sample values are unchanged from the source (still BT.601 limited range).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct I420 {
    pub width: usize,
    pub height: usize,
    /// `width * height` bytes.
    pub y: Vec<u8>,
    /// `(width / 2) * (height / 2)` bytes.
    pub u: Vec<u8>,
    /// `(width / 2) * (height / 2)` bytes.
    pub v: Vec<u8>,
}

/// Convert to I420. YUY2 has colour for every row and I420 for every second row: each output colour sample is
/// the rounded average of the two rows it covers. The height must be even.
pub fn to_i420(src: &Yuy2) -> Result<I420, Error> {
    let (w, h) = (src.width, src.height);
    if h % 2 != 0 {
        return Err(Error::OddHeight);
    }
    let n = w.checked_mul(h).ok_or(Error::TooLarge)?;
    let mut y = Vec::with_capacity(n);
    let mut u = Vec::with_capacity(n / 4);
    let mut v = Vec::with_capacity(n / 4);
    for row in 0..h {
        y.extend(src.row(row).iter().step_by(2));
    }
    for row in (0..h).step_by(2) {
        for (a, b) in src.row(row).chunks_exact(4).zip(src.row(row + 1).chunks_exact(4)) {
            u.push(((u16::from(a[1]) + u16::from(b[1]) + 1) / 2) as u8);
            v.push(((u16::from(a[3]) + u16::from(b[3]) + 1) / 2) as u8);
        }
    }
    Ok(I420 { width: w, height: h, y, u, v })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::xrgb::unpack;

    #[test]
    fn known_colours() {
        // Reference points of BT.601 limited range: black, white, mid grey and the 100% colour bars.
        assert_eq!(pixel(16, 128, 128), 0x0000_0000);
        assert_eq!(pixel(235, 128, 128), 0x00FF_FFFF);
        assert_eq!(pixel(126, 128, 128), 0x0080_8080);
        let near = |px: u32, want: [u8; 3]| unpack(px).iter().zip(want).all(|(a, b)| a.abs_diff(b) <= 2);
        assert!(near(pixel(81, 90, 240), [255, 0, 0]), "red: {:06x}", pixel(81, 90, 240));
        assert!(near(pixel(145, 54, 34), [0, 255, 0]), "green: {:06x}", pixel(145, 54, 34));
        assert!(near(pixel(41, 240, 110), [0, 0, 255]), "blue: {:06x}", pixel(41, 240, 110));
        assert!(near(pixel(210, 16, 146), [255, 255, 0]), "yellow: {:06x}", pixel(210, 16, 146));
    }

    #[test]
    fn out_of_range_samples_are_clamped() {
        assert_eq!(pixel(0, 128, 128), 0);
        assert_eq!(pixel(255, 128, 128), 0x00FF_FFFF);
        for (y, u, v) in [(0, 0, 0), (255, 255, 255), (0, 255, 0), (255, 0, 255)] {
            assert_eq!(pixel(y, u, v) >> 24, 0);
        }
    }

    /// 4 x 2: the luma of pixel (x, y) is 16 + 10 * (4 * y + x); each pair has its own colour.
    fn sample() -> Vec<u8> {
        vec![16, 100, 26, 200, 36, 110, 46, 210, 56, 120, 66, 220, 76, 130, 86, 230]
    }

    #[test]
    fn pairs_share_their_colour() {
        let data = sample();
        let img = to_xrgb(&Yuy2::packed(&data, 4, 2).unwrap(), false).unwrap();
        assert_eq!((img.width(), img.height()), (4, 2));
        assert_eq!(img.pixels()[0], pixel(16, 100, 200));
        assert_eq!(img.pixels()[1], pixel(26, 100, 200));
        assert_eq!(img.pixels()[2], pixel(36, 110, 210));
        assert_eq!(img.pixels()[7], pixel(86, 130, 230));
    }

    #[test]
    fn mirror_reverses_every_row() {
        let data = sample();
        let src = Yuy2::packed(&data, 4, 2).unwrap();
        let plain = to_xrgb(&src, false).unwrap();
        let mirrored = to_xrgb(&src, true).unwrap();
        for y in 0..2 {
            let mut row = plain.pixels()[y * 4..y * 4 + 4].to_vec();
            row.reverse();
            assert_eq!(&mirrored.pixels()[y * 4..y * 4 + 4], &row[..]);
        }
    }

    #[test]
    fn stride_padding_is_skipped() {
        let mut padded = vec![0xEEu8; 12 * 2];
        padded[..8].copy_from_slice(&sample()[..8]);
        padded[12..20].copy_from_slice(&sample()[8..]);
        let a = to_xrgb(&Yuy2::new(&padded, 4, 2, 12).unwrap(), false).unwrap();
        let data = sample();
        let b = to_xrgb(&Yuy2::packed(&data, 4, 2).unwrap(), false).unwrap();
        assert_eq!(a, b);
        assert!(Yuy2::new(&padded[..20], 4, 2, 12).is_ok(), "the last row needs no padding");
    }

    #[test]
    fn bad_buffers_are_errors_not_panics() {
        let data = sample();
        assert_eq!(Yuy2::packed(&data, 3, 2).err(), Some(Error::OddWidth));
        assert_eq!(Yuy2::packed(&data, 0, 2).err(), Some(Error::ZeroSize));
        assert_eq!(Yuy2::packed(&data, 4, 0).err(), Some(Error::ZeroSize));
        assert_eq!(Yuy2::packed(&data[..15], 4, 2).err(), Some(Error::ShortBuffer));
        assert_eq!(Yuy2::packed(&[], 2, 1).err(), Some(Error::ShortBuffer));
        assert_eq!(Yuy2::new(&data, 4, 2, 7).err(), Some(Error::BadStride));
        assert_eq!(Yuy2::new(&data, 4, 2, usize::MAX).err(), Some(Error::TooLarge));
        assert_eq!(Yuy2::packed(&data, usize::MAX - 1, 2).err(), Some(Error::TooLarge));
        let src = Yuy2::packed(&data, 4, 2).unwrap();
        let mut small = [0u32; 7];
        assert_eq!(to_xrgb_into(&src, false, &mut small), Err(Error::BadDestination));
        assert_eq!(to_i420(&Yuy2::packed(&data, 4, 1).unwrap()).err(), Some(Error::OddHeight));
    }

    #[test]
    fn i420_keeps_luma_and_averages_colour_rows() {
        let data = sample();
        let p = to_i420(&Yuy2::packed(&data, 4, 2).unwrap()).unwrap();
        assert_eq!(p.y, [16, 26, 36, 46, 56, 66, 76, 86]);
        assert_eq!(p.u, [110, 120]);
        assert_eq!(p.v, [210, 220]);
        let odd = [16, 1, 16, 3, 16, 2, 16, 4];
        let p = to_i420(&Yuy2::packed(&odd, 2, 2).unwrap()).unwrap();
        assert_eq!((p.u[0], p.v[0]), (2, 4), "averages round half up");
    }
}
