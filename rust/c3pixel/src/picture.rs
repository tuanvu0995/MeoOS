//! A decoded picture that may be transparent, and the size limits every file decoder obeys.
//!
//! `Image` is XRGB8888 and its top byte means nothing. A file can hold transparency, so decoders return a
//! `Picture`: an image plus the statement whether the top byte is alpha. Only code that knows about `alpha`
//! may read that byte.

use crate::frame::{Image, Rect};
use alloc::vec::Vec;

/// What a decoder may accept. Checked against the header before any pixel memory is requested.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Limits {
    /// Longest side in pixels.
    pub side: usize,
    /// Most pixels in the file's own size.
    pub pixels: usize,
}

impl Default for Limits {
    /// 16384 per side and 64 megapixels: 256 MB at four bytes per pixel.
    fn default() -> Limits {
        Limits { side: 16384, pixels: 64_000_000 }
    }
}

/// Why a picture file was not decoded.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// Damaged, cut short, or not a file of this format.
    Invalid,
    /// A valid file of a kind that is not handled.
    Unsupported,
    /// Above the limits, or there is no memory for it.
    TooLarge,
}

impl Limits {
    /// The number of pixels, when the size is allowed.
    pub fn check(&self, width: usize, height: usize) -> Result<usize, Error> {
        if width == 0 || height == 0 {
            return Err(Error::Invalid);
        }
        match width.checked_mul(height) {
            Some(n) if width <= self.side && height <= self.side && n <= self.pixels => Ok(n),
            _ => Err(Error::TooLarge),
        }
    }
}

/// `n` pixels of value `px`, or `TooLarge` when there is no memory.
pub(crate) fn alloc_pixels(n: usize, px: u32) -> Result<Vec<u32>, Error> {
    let mut v = Vec::new();
    v.try_reserve_exact(n).map_err(|_| Error::TooLarge)?;
    v.resize(n, px);
    Ok(v)
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Picture {
    /// With `alpha`, a pixel is `0xAARRGGBB` and the colour is not multiplied by the alpha value.
    pub image: Image,
    pub alpha: bool,
}

impl Picture {
    pub fn opaque(image: Image) -> Picture {
        Picture { image, alpha: false }
    }

    pub fn width(&self) -> usize {
        self.image.width
    }

    pub fn height(&self) -> usize {
        self.image.height
    }

    /// The part inside `r`, or None when `r` and the picture do not overlap.
    pub fn crop(&self, r: Rect) -> Option<Picture> {
        Some(Picture { image: self.image.frame().crop(r)?, alpha: self.alpha })
    }

    /// Lay the picture on a plain colour. An opaque picture comes back unchanged.
    pub fn flatten(self, background: u32) -> Image {
        let Picture { mut image, alpha } = self;
        if alpha {
            for p in &mut image.px {
                *p = mix(background, *p, *p >> 24);
            }
        }
        image
    }
}

/// `over` on top of `under` with an opacity of 0 to 255. The top byte of the result is zero.
pub(crate) fn mix(under: u32, over: u32, opacity: u32) -> u32 {
    let channel = |shift: u32| {
        let (u, o) = ((under >> shift) & 0xFF, (over >> shift) & 0xFF);
        ((u * (255 - opacity) + o * opacity + 127) / 255) << shift
    };
    channel(16) | channel(8) | channel(0)
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    #[test]
    fn limits_hold_for_absurd_sizes() {
        let l = Limits::default();
        assert_eq!(l.check(8000, 8000), Ok(64_000_000));
        assert_eq!(l.check(8001, 8000), Err(Error::TooLarge));
        assert_eq!(l.check(16385, 1), Err(Error::TooLarge));
        assert_eq!(l.check(usize::MAX, usize::MAX), Err(Error::TooLarge));
        assert_eq!(l.check(0, 5), Err(Error::Invalid));
    }

    #[test]
    fn flatten_uses_the_alpha_byte_only_when_it_counts() {
        let img = Image::from_vec(vec![0x00FF_0000, 0x80FF_0000, 0xFFFF_0000], 3, 1).unwrap();
        let p = Picture { image: img.clone(), alpha: true };
        assert_eq!(p.flatten(0x0000_00FF).pixels(), &[0x0000_00FF, 0x0080_007F, 0x00FF_0000]);
        assert_eq!(Picture::opaque(img.clone()).flatten(0), img);
    }
}
