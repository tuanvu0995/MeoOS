//! Brightness, contrast and colour strength.

use crate::frame::Image;

/// Each value runs from -100 to 100; 0 changes nothing. Values outside are limited.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Adjust {
    pub brightness: i32,
    pub contrast: i32,
    /// -100 is a grey picture.
    pub colour: i32,
}

/// Change `img` in place. The top byte of each pixel is kept.
pub fn apply(img: &mut Image, a: &Adjust) {
    let (b, c, s) = (a.brightness.clamp(-100, 100), a.contrast.clamp(-100, 100), a.colour.clamp(-100, 100));
    if (b, c, s) == (0, 0, 0) {
        return;
    }
    // Contrast is a slope around middle grey: 0 at -100, 1 at 0, 3 at 100.
    let slope = if c < 0 { 100 + c } else { 100 + 2 * c };
    let table: [i32; 256] =
        core::array::from_fn(|v| (128 + (v as i32 - 128) * slope / 100 + b * 127 / 100).clamp(0, 255));
    let strength = 100 + s;
    for p in &mut img.px {
        let [r, g, bl] = [16, 8, 0].map(|shift| table[((*p >> shift) & 0xFF) as usize]);
        let grey = (r * 77 + g * 150 + bl * 29 + 128) >> 8;
        let out = |v: i32| (grey + (v - grey) * strength / 100).clamp(0, 255) as u32;
        *p = (*p & 0xFF00_0000) | out(r) << 16 | out(g) << 8 | out(bl);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    fn one(px: u32, brightness: i32, contrast: i32, colour: i32) -> u32 {
        let mut i = Image::from_vec(vec![px], 1, 1).unwrap();
        apply(&mut i, &Adjust { brightness, contrast, colour });
        i.pixels()[0]
    }

    #[test]
    fn values() {
        assert_eq!(one(0x8012_3456, 0, 0, 0), 0x8012_3456);
        assert_eq!(one(0x8040_4040, 100, 0, 0), 0x80BF_BFBF, "alpha is kept");
        assert_eq!(one(0x0012_FF00, 0, -100, 0), 0x0080_8080);
        assert_eq!(one(0x00FF_0000, 0, 0, -100), 0x004D_4D4D);
        assert_eq!(one(0x0040_80C0, 0, 100, 0), 0x0000_80FF);
        assert_eq!(one(0x00FF_FFFF, 1000, 1000, 1000), 0x00FF_FFFF);
        assert_eq!(one(0x0000_0000, -1000, 0, 0), 0);
    }
}
