//! XRGB8888 to I420 (BT.601, studio range), what the encoder takes.
use alloc::vec::Vec;

/// A picture as three planes: brightness for every pixel, the two colour differences for every 2 x 2 block.
pub struct I420 {
    pub y: Vec<u8>,
    pub u: Vec<u8>,
    pub v: Vec<u8>,
    width: usize,
    height: usize,
}

fn rgb(p: u32) -> (i32, i32, i32) {
    ((p >> 16 & 255) as i32, (p >> 8 & 255) as i32, (p & 255) as i32)
}

impl I420 {
    pub fn new(width: usize, height: usize) -> Option<I420> {
        let chroma = width.div_ceil(2) * height.div_ceil(2);
        Some(I420 { y: crate::zeroed(width * height)?, u: crate::zeroed(chroma)?, v: crate::zeroed(chroma)?, width, height })
    }

    /// Convert `pixels`, row after row, `width * height` of them.
    pub fn fill(&mut self, pixels: &[u32]) {
        let (width, height) = (self.width, self.height);
        for (y, p) in self.y.iter_mut().zip(pixels) {
            let (r, g, b) = rgb(*p);
            *y = (((66 * r + 129 * g + 25 * b + 128) >> 8) + 16) as u8;
        }
        let half = width.div_ceil(2);
        for by in 0..height.div_ceil(2) {
            let top = &pixels[2 * by * width..][..width];
            let bottom = if 2 * by + 1 < height { &pixels[(2 * by + 1) * width..][..width] } else { top };
            for bx in 0..half {
                let right = (2 * bx + 1).min(width - 1);
                let (mut r, mut g, mut b) = (0, 0, 0);
                for p in [top[2 * bx], top[right], bottom[2 * bx], bottom[right]] {
                    let c = rgb(p);
                    (r, g, b) = (r + c.0, g + c.1, b + c.2);
                }
                let (r, g, b) = ((r + 2) / 4, (g + 2) / 4, (b + 2) / 4);
                self.u[by * half + bx] = (((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128) as u8;
                self.v[by * half + bx] = (((112 * r - 94 * g - 18 * b + 128) >> 8) + 128) as u8;
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn black_white_and_red() {
        for (rgb, yuv) in [(0x000000, (16, 128, 128)), (0xFF_FFFF, (235, 128, 128)), (0xFF_0000, (82, 90, 240))] {
            let mut p = I420::new(3, 3).unwrap();
            p.fill(&[rgb; 9]);
            assert!(p.y.iter().all(|v| *v == yuv.0));
            assert!(p.u.len() == 4 && p.u.iter().all(|v| *v == yuv.1));
            assert!(p.v.iter().all(|v| *v == yuv.2));
        }
    }
}
