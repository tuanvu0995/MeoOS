//! Text for the Text tool: drawn with the system font into a buffer of its own, then scaled to the size it
//! has in the picture. The result is a coverage value per pixel, which `c3pixel::draw` paints in any color.

use alloc::vec::Vec;
use meokit::gfx::{font_height, text_width, Font, Surface};

/// Longest side of rendered text, in pixels.
const SIDE_MAX: usize = 4096;

/// The coverage of `text` with its line box `height` pixels high: (width, values row by row). None for an
/// empty text or one that would be too large.
pub fn cover(text: &str, height: usize) -> Option<(usize, Vec<u8>)> {
    // the large face has the sharper glyphs, but only the ASCII ones
    let font = if text.is_ascii() { Font::Large } else { Font::Bold };
    let (sw, sh) = (text_width(font, text).max(0) as usize, font_height(font).max(1) as usize);
    let width = (sw * height).div_ceil(sh);
    if sw == 0 || height == 0 || width > SIDE_MAX || height > SIDE_MAX {
        return None;
    }
    let mut px = alloc::vec![0u32; sw * sh];
    Surface::over(&mut px, sw as i32, sh as i32).text(font, 0, 0, text, 0xFFFF_FFFF);
    // bilinear, in 1/256 of a source pixel
    let at = |v: usize, from: usize, to: usize| {
        let p = ((2 * v + 1) * from * 128 / to).saturating_sub(128);
        let i = (p / 256).min(from - 1);
        (i, (i + 1).min(from - 1), (p % 256) as u32)
    };
    let mut out = Vec::new();
    out.try_reserve_exact(width * height).ok()?;
    let value = |x: usize, y: usize| (px[y * sw + x] >> 8) & 0xFF;
    for y in 0..height {
        let (y0, y1, fy) = at(y, sh, height);
        for x in 0..width {
            let (x0, x1, fx) = at(x, sw, width);
            let top = value(x0, y0) * (256 - fx) + value(x1, y0) * fx;
            let bottom = value(x0, y1) * (256 - fx) + value(x1, y1) * fx;
            out.push(((top * (256 - fy) + bottom * fy) >> 16) as u8);
        }
    }
    Some((width, out))
}
