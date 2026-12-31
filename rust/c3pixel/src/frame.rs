//! Pixel buffers: `Rect`, the borrowed `Frame` (pixels that live elsewhere, such as a window surface or a
//! screen capture, possibly with rows longer than the picture) and the owned `Image`.

use alloc::vec::Vec;

/// A rectangle in pixels. `w` and `h` are sizes, so the rectangle covers `x .. x + w` and `y .. y + h`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Rect {
    pub x: i32,
    pub y: i32,
    pub w: i32,
    pub h: i32,
}

impl Rect {
    pub const fn new(x: i32, y: i32, w: i32, h: i32) -> Rect {
        Rect { x, y, w, h }
    }

    /// True when the rectangle covers no pixel.
    pub const fn is_empty(&self) -> bool {
        self.w <= 0 || self.h <= 0
    }

    pub const fn contains(&self, x: i32, y: i32) -> bool {
        x >= self.x && y >= self.y && x < self.x.saturating_add(self.w) && y < self.y.saturating_add(self.h)
    }

    /// The part of the rectangle inside `0 .. w` by `0 .. h`, or None when nothing is left.
    pub fn clip_to(&self, w: i32, h: i32) -> Option<Rect> {
        let x0 = self.x.max(0);
        let y0 = self.y.max(0);
        let x1 = self.x.saturating_add(self.w).min(w);
        let y1 = self.y.saturating_add(self.h).min(h);
        if x1 > x0 && y1 > y0 {
            Some(Rect::new(x0, y0, x1 - x0, y1 - y0))
        } else {
            None
        }
    }
}

/// Borrowed XRGB8888 pixels: `height` rows of `width` pixels, each row starting `stride` pixels after the
/// one before (`stride >= width`; the pixels between `width` and `stride` are never read).
#[derive(Clone, Copy)]
pub struct Frame<'a> {
    px: &'a [u32],
    width: usize,
    height: usize,
    stride: usize,
}

impl<'a> Frame<'a> {
    /// None when a size is zero, `stride < width`, or `px` is too short for the last row.
    pub fn new(px: &'a [u32], width: usize, height: usize, stride: usize) -> Option<Frame<'a>> {
        if width == 0 || height == 0 || stride < width {
            return None;
        }
        let need = stride.checked_mul(height - 1)?.checked_add(width)?;
        if px.len() < need {
            return None;
        }
        Some(Frame { px, width, height, stride })
    }

    pub fn width(&self) -> usize {
        self.width
    }

    pub fn height(&self) -> usize {
        self.height
    }

    /// Row `y` (`y < height`), exactly `width` pixels.
    pub fn row(&self, y: usize) -> &'a [u32] {
        &self.px[y * self.stride..y * self.stride + self.width]
    }

    /// Copy the part of `r` that lies inside the frame. None when `r` and the frame do not overlap.
    pub fn crop(&self, r: Rect) -> Option<Image> {
        let w = i32::try_from(self.width).unwrap_or(i32::MAX);
        let h = i32::try_from(self.height).unwrap_or(i32::MAX);
        let c = r.clip_to(w, h)?;
        let (x, y, cw, ch) = (c.x as usize, c.y as usize, c.w as usize, c.h as usize);
        let mut px = Vec::with_capacity(cw * ch);
        for row in y..y + ch {
            px.extend_from_slice(&self.row(row)[x..x + cw]);
        }
        Some(Image { px, width: cw, height: ch })
    }
}

/// Owned XRGB8888 pixels without padding: row `y` starts at `y * width`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Image {
    pub(crate) px: Vec<u32>,
    pub(crate) width: usize,
    pub(crate) height: usize,
}

impl Image {
    /// None when a size is zero or `px.len() != width * height`.
    pub fn from_vec(px: Vec<u32>, width: usize, height: usize) -> Option<Image> {
        if width == 0 || height == 0 || width.checked_mul(height) != Some(px.len()) {
            return None;
        }
        Some(Image { px, width, height })
    }

    pub fn width(&self) -> usize {
        self.width
    }

    pub fn height(&self) -> usize {
        self.height
    }

    pub fn pixels(&self) -> &[u32] {
        &self.px
    }

    pub fn frame(&self) -> Frame<'_> {
        Frame { px: &self.px, width: self.width, height: self.height, stride: self.width }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    /// A 4 x 3 picture in a buffer with stride 6; pixel value = 10 * y + x, padding = 99.
    fn padded() -> Vec<u32> {
        let mut v = vec![99u32; 6 * 3];
        for y in 0..3 {
            for x in 0..4 {
                v[y * 6 + x] = (10 * y + x) as u32;
            }
        }
        v
    }

    #[test]
    fn frame_checks_its_arguments() {
        let v = padded();
        assert!(Frame::new(&v, 4, 3, 6).is_some());
        assert!(Frame::new(&v[..16], 4, 3, 6).is_some(), "the last row needs no padding");
        assert!(Frame::new(&v[..15], 4, 3, 6).is_none());
        assert!(Frame::new(&v, 0, 3, 6).is_none());
        assert!(Frame::new(&v, 4, 0, 6).is_none());
        assert!(Frame::new(&v, 4, 3, 3).is_none());
        assert!(Frame::new(&v, usize::MAX, usize::MAX, usize::MAX).is_none());
    }

    #[test]
    fn crop_skips_the_padding() {
        let v = padded();
        let f = Frame::new(&v, 4, 3, 6).unwrap();
        let c = f.crop(Rect::new(1, 1, 2, 2)).unwrap();
        assert_eq!((c.width(), c.height()), (2, 2));
        assert_eq!(c.pixels(), &[11, 12, 21, 22]);
        assert_eq!(f.crop(Rect::new(0, 0, 4, 3)).unwrap().pixels().len(), 12);
    }

    #[test]
    fn crop_is_clipped_to_the_frame() {
        let v = padded();
        let f = Frame::new(&v, 4, 3, 6).unwrap();
        let c = f.crop(Rect::new(-5, 2, 7, 50)).unwrap();
        assert_eq!((c.width(), c.height()), (2, 1));
        assert_eq!(c.pixels(), &[20, 21]);
        assert!(f.crop(Rect::new(4, 0, 2, 2)).is_none());
        assert!(f.crop(Rect::new(0, 0, 0, 2)).is_none());
        assert!(f.crop(Rect::new(i32::MAX, i32::MAX, i32::MAX, i32::MAX)).is_none());
        assert_eq!(f.crop(Rect::new(i32::MIN, i32::MIN, i32::MAX, i32::MAX)), None);
    }

    #[test]
    fn rect_basics() {
        let r = Rect::new(2, 3, 4, 5);
        assert!(r.contains(2, 3) && r.contains(5, 7));
        assert!(!r.contains(6, 3) && !r.contains(2, 8) && !r.contains(1, 3));
        assert!(Rect::new(0, 0, 0, 5).is_empty());
        assert_eq!(r.clip_to(4, 4), Some(Rect::new(2, 3, 2, 1)));
    }

    #[test]
    fn image_from_vec_checks_the_length() {
        assert!(Image::from_vec(vec![0; 6], 3, 2).is_some());
        assert!(Image::from_vec(vec![0; 5], 3, 2).is_none());
        assert!(Image::from_vec(vec![], 0, 0).is_none());
    }
}
