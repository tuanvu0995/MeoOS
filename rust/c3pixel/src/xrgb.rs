//! XRGB8888 pixel helpers: one `u32` per pixel, `0x00RRGGBB`. The top byte carries no meaning; readers ignore
//! it and writers set it to zero.

/// Pack three 8-bit channels into a pixel.
pub const fn pack(r: u8, g: u8, b: u8) -> u32 {
    ((r as u32) << 16) | ((g as u32) << 8) | b as u32
}

/// The channels of a pixel as `[r, g, b]`.
pub const fn unpack(px: u32) -> [u8; 3] {
    [(px >> 16) as u8, (px >> 8) as u8, px as u8]
}

/// Write `src` as packed 8-bit RGB (3 bytes per pixel) into `dst`. Converts as many pixels as fit in both.
pub fn to_rgb8(src: &[u32], dst: &mut [u8]) {
    for (p, out) in src.iter().zip(dst.as_chunks_mut::<3>().0) {
        *out = unpack(*p);
    }
}

/// Lay `color` over a pixel, `percent` (0 to 100) of the result being `color`. Used to dim what lies outside a
/// selection without an alpha channel.
pub const fn shade(px: u32, color: u32, percent: u32) -> u32 {
    let p = if percent > 100 { 100 } else { percent };
    let r = (((px >> 16) & 0xFF) * (100 - p) + ((color >> 16) & 0xFF) * p) / 100;
    let g = (((px >> 8) & 0xFF) * (100 - p) + ((color >> 8) & 0xFF) * p) / 100;
    let b = ((px & 0xFF) * (100 - p) + (color & 0xFF) * p) / 100;
    (r << 16) | (g << 8) | b
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pack_and_unpack() {
        assert_eq!(pack(0x12, 0x34, 0x56), 0x0012_3456);
        assert_eq!(unpack(0xFF12_3456), [0x12, 0x34, 0x56]);
    }

    #[test]
    fn rgb8_stops_at_the_shorter_side() {
        let mut out = [0u8; 7];
        to_rgb8(&[0x0001_0203, 0x0004_0506, 0x0007_0809], &mut out);
        assert_eq!(out, [1, 2, 3, 4, 5, 6, 0]);
    }

    #[test]
    fn shade_mixes_each_channel() {
        assert_eq!(shade(0x00FF_FFFF, 0, 0), 0x00FF_FFFF);
        assert_eq!(shade(0xAAFF_FFFF, 0, 100), 0);
        assert_eq!(shade(0x00C8_6432, 0, 50), 0x0064_3219);
        assert_eq!(shade(0x00C8_6432, 0x0010_2030, 250), 0x0010_2030);
        assert_eq!(shade(0x00DA_D4C3, 0x0028_241C, 42), 0x008F_8A7C);
    }
}
