//! Downscaling by box filter: every destination pixel is the average of the source pixels it covers. Integer
//! arithmetic only. Used for thumbnails; it never enlarges.

use crate::frame::{Frame, Image};
use alloc::vec::Vec;

/// The size of `width` x `height` scaled down to `target_width`, keeping the aspect ratio (rounded to the
/// nearest pixel, at least 1 high). A picture already narrower than the target keeps its size.
pub fn fit_width(width: usize, height: usize, target_width: usize) -> (usize, usize) {
    if width == 0 || height == 0 || target_width == 0 || width <= target_width {
        return (width, height);
    }
    let h = (height as u64 * target_width as u64 + width as u64 / 2) / width as u64;
    (target_width, (h as usize).max(1))
}

/// Scale `src` down to `width` x `height`. A size of zero or larger than the source is limited to the source,
/// so the result is never enlarged.
pub fn downscale(src: &Frame, width: usize, height: usize) -> Image {
    let (sw, sh) = (src.width(), src.height());
    let dw = width.clamp(1, sw);
    let dh = height.clamp(1, sh);
    let mut px = Vec::with_capacity(dw * dh);
    for dy in 0..dh {
        let y0 = dy * sh / dh;
        let y1 = ((dy + 1) * sh / dh).max(y0 + 1);
        for dx in 0..dw {
            let x0 = dx * sw / dw;
            let x1 = ((dx + 1) * sw / dw).max(x0 + 1);
            let (mut r, mut g, mut b) = (0u64, 0u64, 0u64);
            for y in y0..y1 {
                for p in &src.row(y)[x0..x1] {
                    r += u64::from((p >> 16) & 0xFF);
                    g += u64::from((p >> 8) & 0xFF);
                    b += u64::from(p & 0xFF);
                }
            }
            let n = ((y1 - y0) * (x1 - x0)) as u64;
            let avg = |sum: u64| ((sum + n / 2) / n) as u32;
            px.push((avg(r) << 16) | (avg(g) << 8) | avg(b));
        }
    }
    Image { px, width: dw, height: dh }
}

/// `src` scaled down to `target_width` pixels wide with its aspect ratio kept (`fit_width`).
pub fn thumbnail(src: &Frame, target_width: usize) -> Image {
    let (w, h) = fit_width(src.width(), src.height(), target_width);
    downscale(src, w, h)
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    #[test]
    fn fit_width_keeps_the_aspect_ratio() {
        assert_eq!(fit_width(1280, 800, 160), (160, 100));
        assert_eq!(fit_width(1920, 1080, 160), (160, 90));
        assert_eq!(fit_width(1000, 3, 160), (160, 1));
        assert_eq!(fit_width(5000, 1, 160), (160, 1));
        assert_eq!(fit_width(100, 50, 160), (100, 50), "never enlarged");
        assert_eq!(fit_width(0, 50, 160), (0, 50));
    }

    #[test]
    fn two_by_two_blocks_are_averaged() {
        let src = vec![
            0x000000, 0x0000FF, 0x101010, 0x101010, //
            0x0000FF, 0x000000, 0x101010, 0x101010, //
            0xFF0000, 0xFF0000, 0x000400, 0x000800, //
            0xFF0000, 0xFF0000, 0x000C00, 0x001000,
        ];
        let f = Frame::new(&src, 4, 4, 4).unwrap();
        let out = downscale(&f, 2, 2);
        assert_eq!(out.pixels(), &[0x000080, 0x101010, 0xFF0000, 0x000A00]);
    }

    #[test]
    fn a_flat_picture_stays_flat_at_any_ratio() {
        let src = vec![0x00123456u32; 37 * 23];
        let f = Frame::new(&src, 37, 23, 37).unwrap();
        for (w, h) in [(1, 1), (5, 7), (36, 22), (37, 23)] {
            let out = downscale(&f, w, h);
            assert_eq!((out.width(), out.height()), (w, h));
            assert!(out.pixels().iter().all(|p| *p == 0x00123456));
        }
    }

    #[test]
    fn never_enlarges_and_ignores_the_top_byte() {
        let src = vec![0xFF000010u32, 0xAA000030];
        let f = Frame::new(&src, 2, 1, 2).unwrap();
        let out = downscale(&f, 10, 10);
        assert_eq!((out.width(), out.height()), (2, 1));
        assert_eq!(out.pixels(), &[0x10, 0x30]);
        assert_eq!(downscale(&f, 0, 0).pixels(), &[0x20]);
    }

    #[test]
    fn thumbnail_of_a_screen() {
        let src = vec![0u32; 1280 * 800];
        let f = Frame::new(&src, 1280, 800, 1280).unwrap();
        let t = thumbnail(&f, 160);
        assert_eq!((t.width(), t.height()), (160, 100));
    }
}
