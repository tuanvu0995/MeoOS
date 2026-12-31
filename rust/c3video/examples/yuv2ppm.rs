//! Converts one raw 4:2:0 picture to a PPM image, to compare with other converters and to look at by eye.
//! Usage: yuv2ppm FILE WIDTH HEIGHT OUT_WIDTH OUT_HEIGHT 601|709 [BITS]   (more than 8 bits: two bytes, low first)

use c3video::{Converter, Matrix, Picture, Plane, Samples};
use std::io::Write;

fn main() -> std::io::Result<()> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let number = |i: usize| args.get(i).and_then(|a| a.parse::<usize>().ok()).unwrap_or(0);
    let (w, h, ow, oh, bits) = (number(1), number(2), number(3), number(4), number(6).max(8) as u8);
    let file = std::fs::read(&args[0])?;
    let words: Vec<u16> = file.chunks_exact(2).map(|b| u16::from_le_bytes([b[0], b[1]])).collect();
    let (cw, c) = (w.div_ceil(2), w.div_ceil(2) * h.div_ceil(2));
    let plane = |from: usize, len: usize, stride| Plane {
        samples: if bits == 8 {
            Samples::Bits8(&file[from..from + len])
        } else {
            Samples::Wide(&words[from..from + len], bits)
        },
        stride,
    };
    let picture = Picture {
        width: w,
        height: h,
        luma: plane(0, w * h, w),
        chroma: Some([plane(w * h, c, cw), plane(w * h + c, c, cw)]),
        half_width: true,
        half_height: true,
        matrix: if number(5) == 601 { Matrix::Bt601 } else { Matrix::Bt709 },
        full_range: false,
    };
    let mut out = vec![0; ow * oh];
    assert!(Converter::new().draw(&picture, 0, &mut out, ow, ow, oh), "sizes do not fit");
    let mut ppm = format!("P6 {ow} {oh} 255\n").into_bytes();
    ppm.extend(out.iter().flat_map(|p| [(p >> 16) as u8, (p >> 8) as u8, *p as u8]));
    std::io::stdout().write_all(&ppm)
}
