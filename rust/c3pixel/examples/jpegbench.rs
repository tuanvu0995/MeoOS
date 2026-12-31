//! Host benchmark for the camera path: how long one frame takes to convert (YUY2 to XRGB8888), to encode
//! (JPEG) and to decode (JPEG to XRGB8888) at webcam sizes. The picture is synthetic: gradients with some
//! texture, encoded at quality 90, 4:2:2, like a webcam's MJPEG frame. Decoding is timed for the crate's own
//! `jpeg_dec` and, for comparison, for the `zune-jpeg` crate built without SIMD (a dev-dependency; it is not
//! part of the library). Numbers are for the host CPU and only compare one build with another.
//!
//!     cargo run --release --example jpegbench -- [ROUNDS] [OUT_DIR]
//!
//! With OUT_DIR the encoded pictures are also written there (`bench-640x480.jpg`, ...), to open in a viewer.

use c3pixel::jpeg_enc::{encode, Source, Subsampling};
use c3pixel::yuv::{self, Yuy2};
use c3pixel::{jpeg_dec, mjpeg};
use std::time::Instant;
use zune_jpeg::zune_core::bytestream::ZCursor;
use zune_jpeg::zune_core::colorspace::ColorSpace;
use zune_jpeg::zune_core::options::DecoderOptions;
use zune_jpeg::JpegDecoder;

/// The reference decoder, to RGB bytes and on to XRGB8888 like `jpeg_dec`.
fn zune(jpeg: &[u8]) -> Vec<u32> {
    let options = DecoderOptions::default().jpeg_set_out_colorspace(ColorSpace::RGB);
    let rgb = JpegDecoder::new_with_options(ZCursor::new(jpeg), options).decode().expect("zune-jpeg");
    rgb.chunks_exact(3).map(|c| c3pixel::xrgb::pack(c[0], c[1], c[2])).collect()
}

/// A YUY2 test frame: a luma gradient with fine texture, slow colour gradients.
fn frame(w: usize, h: usize) -> Vec<u8> {
    let mut v = Vec::with_capacity(w * h * 2);
    let mut seed = 12345u32;
    for y in 0..h {
        for x in 0..w {
            seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            let luma = 16 + (x * 180 / w + y * 30 / h) as u32 + (seed >> 29);
            let chroma = if x % 2 == 0 { 96 + y * 64 / h } else { 160 - x * 64 / w };
            v.push(luma.min(235) as u8);
            v.push(chroma as u8);
        }
    }
    v
}

fn ms_per_round(rounds: u32, mut f: impl FnMut()) -> f64 {
    let start = Instant::now();
    for _ in 0..rounds {
        f();
    }
    start.elapsed().as_secs_f64() * 1000.0 / f64::from(rounds)
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let rounds: u32 = args.get(1).and_then(|s| s.parse().ok()).unwrap_or(20);
    for (w, h) in [(640usize, 480usize), (1280, 720)] {
        let data = frame(w, h);
        let src = Yuy2::packed(&data, w, h).expect("frame");
        let jpeg = encode(&Source::Yuy2(src), 90, Subsampling::S422).expect("encode");
        if let Some(dir) = args.get(2) {
            std::fs::write(format!("{dir}/bench-{w}x{h}.jpg"), &jpeg).expect("write");
        }
        let mut px = vec![0u32; w * h];
        let convert = ms_per_round(rounds, || yuv::to_xrgb_into(&src, false, &mut px).expect("convert"));
        let enc = ms_per_round(rounds.min(5), || drop(encode(&Source::Yuy2(src), 90, Subsampling::S422)));
        let dec = ms_per_round(rounds, || drop(jpeg_dec::decode(&jpeg, w, h).expect("decode")));
        let reference = ms_per_round(rounds, || drop(zune(&jpeg)));
        assert!(mjpeg::inspect(&jpeg).expect("inspect").has_huffman_tables);
        let size = jpeg.len();
        println!("{w} x {h}: JPEG {size} bytes; per frame: YUY2 to XRGB {convert:.2} ms, JPEG encode {enc:.2} ms, \
                  JPEG decode {dec:.2} ms (zune-jpeg {reference:.2} ms); {rounds} rounds");
    }
}
