//! Measures the conversion on made-up pictures. Usage: cargo run --release --example speed

use c3video::{Converter, Matrix, Picture, Plane, Samples};
use std::time::Instant;

fn main() {
    let sizes = [
        ((1920, 1080), (1920, 1080)),
        ((1920, 1080), (1280, 720)),
        ((1280, 720), (1920, 1080)),
        ((3840, 2160), (1920, 1080)),
    ];
    for ((w, h), (ow, oh)) in sizes {
        let noise = |n: usize| (0..n).map(|i| ((i * 7919) >> 5) as u8).collect::<Vec<_>>();
        let (y, u, v) = (noise(w * h), noise(w * h / 4), noise(w * h / 4));
        let plane = |s, stride| Plane { samples: Samples::Bits8(s), stride };
        let p = Picture {
            width: w,
            height: h,
            luma: plane(&y, w),
            chroma: Some([plane(&u, w / 2), plane(&v, w / 2)]),
            half_width: true,
            half_height: true,
            matrix: Matrix::Bt709,
            full_range: false,
        };
        let mut out = vec![0; ow * oh];
        let mut c = Converter::new();
        c.draw(&p, 0, &mut out, ow, ow, oh);
        let start = Instant::now();
        for _ in 0..50 {
            assert!(c.draw(&p, 0, &mut out, ow, ow, oh));
        }
        println!("{w}x{h} to {ow}x{oh}: {:.2} ms", start.elapsed().as_secs_f64() * 20.0);
    }
}
