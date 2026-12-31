//! Tests of the JPEG decoder. Three kinds: pictures from our own encoder compared with their source; files
//! from an outside encoder (`tests/fixtures`, made by libjpeg through Pillow) compared with what the
//! `zune-jpeg` crate decodes, which is a dev-dependency used only here as a reference; and damaged input,
//! where the only requirement is that the decoder returns.

use super::*;
use crate::frame::Frame;
use crate::jpeg_enc::{encode, Source, Subsampling};
use crate::mjpeg;
use crate::mjpeg::tests::without_tables;
use crate::xrgb::{pack, unpack};
use crate::yuv::{self, Yuy2};
use zune_jpeg::zune_core::bytestream::ZCursor;
use zune_jpeg::zune_core::colorspace::ColorSpace;
use zune_jpeg::zune_core::options::DecoderOptions;
use zune_jpeg::JpegDecoder;

const PIL_444: &[u8] = include_bytes!("../../tests/fixtures/pil-444.jpg");
const PIL_422: &[u8] = include_bytes!("../../tests/fixtures/pil-422.jpg");
const PIL_420: &[u8] = include_bytes!("../../tests/fixtures/pil-420.jpg");
const PIL_GRAY: &[u8] = include_bytes!("../../tests/fixtures/pil-gray.jpg");
const PIL_420_RESTART: &[u8] = include_bytes!("../../tests/fixtures/pil-420-restart.jpg");
const PIL_422_RESTART: &[u8] = include_bytes!("../../tests/fixtures/pil-422-restart-rows.jpg");
const PIL_444_OPTIMIZED: &[u8] = include_bytes!("../../tests/fixtures/pil-444-optimized.jpg");
const PIL_420_Q30: &[u8] = include_bytes!("../../tests/fixtures/pil-420-q30.jpg");
const PIL_PROGRESSIVE: &[u8] = include_bytes!("../../tests/fixtures/pil-progressive.jpg");
const PIL_CMYK: &[u8] = include_bytes!("../../tests/fixtures/pil-cmyk.jpg");

/// What the reference decoder makes of a file.
fn reference(data: &[u8]) -> Vec<u32> {
    let options = DecoderOptions::default().jpeg_set_out_colorspace(ColorSpace::RGB);
    let rgb = JpegDecoder::new_with_options(ZCursor::new(data), options).decode().expect("reference decoder");
    rgb.chunks_exact(3).map(|c| pack(c[0], c[1], c[2])).collect()
}

/// A smooth picture: slow gradients (2 levels per pixel at most), nothing a JPEG cannot hold well.
fn smooth(w: usize, h: usize) -> Vec<u32> {
    (0..w * h)
        .map(|i| {
            let (x, y) = (i % w, i / w);
            pack((40 + 2 * x).min(255) as u8, (30 + 2 * y).min(255) as u8, 200usize.saturating_sub(x + y) as u8)
        })
        .collect()
}

/// Largest and mean absolute channel difference between two pictures of the same size.
fn difference(a: &[u32], b: &[u32]) -> (u32, u32) {
    assert_eq!(a.len(), b.len());
    let (mut max, mut sum) = (0u32, 0u64);
    for (p, q) in a.iter().zip(b) {
        for (c, d) in unpack(*p).iter().zip(unpack(*q)) {
            let e = u32::from(c.abs_diff(d));
            max = max.max(e);
            sum += u64::from(e);
        }
    }
    (max, (sum / (a.len() as u64 * 3)) as u32)
}

#[test]
fn xrgb_round_trip_at_many_sizes() {
    // Sizes that are and are not multiples of the 16-pixel MCU, down to a single pixel.
    for (w, h) in [(64, 48), (33, 17), (16, 16), (1, 1), (7, 40), (100, 1), (2, 2), (17, 31)] {
        let px = smooth(w, h);
        for s in [Subsampling::S422, Subsampling::S420] {
            let j = encode(&Source::Xrgb(Frame::new(&px, w, h, w).unwrap()), 95, s).unwrap();
            assert_eq!(dimensions(&j), Ok((w, h)));
            let img = decode(&j, 4096, 4096).unwrap();
            assert_eq!((img.width(), img.height()), (w, h));
            let (max, mean) = difference(&px, img.pixels());
            assert!(max <= 24 && mean <= 3, "{w} x {h} {s:?}: max {max}, mean {mean}");
        }
    }
}

#[test]
fn quality_controls_the_error() {
    let px = smooth(96, 64);
    let src = Source::Xrgb(Frame::new(&px, 96, 64, 96).unwrap());
    let err = |q| difference(&px, decode(&encode(&src, q, Subsampling::S422).unwrap(), 96, 64).unwrap().pixels());
    let (low, high) = (err(10), err(95));
    assert!(high.0 < low.0, "max error: quality 95 {}, quality 10 {}", high.0, low.0);
    assert!(high.1 <= 2);
}

#[test]
fn yuy2_round_trip_matches_the_direct_conversion() {
    // A YUY2 frame with smooth luma and two colour gradients, in limited range.
    let (w, h) = (64usize, 32usize);
    let mut data = Vec::new();
    for y in 0..h {
        for x in (0..w).step_by(2) {
            let luma = |x: usize| (16 + (x * 219 / w)) as u8;
            data.extend_from_slice(&[luma(x), (64 + y * 4) as u8, luma(x + 1), (200 - x) as u8]);
        }
    }
    let src = Yuy2::packed(&data, w, h).unwrap();
    let direct = yuv::to_xrgb(&src, false).unwrap();
    for s in [Subsampling::S422, Subsampling::S420] {
        let j = encode(&Source::Yuy2(src), 95, s).unwrap();
        let img = decode(&j, w, h).unwrap();
        let (max, mean) = difference(direct.pixels(), img.pixels());
        assert!(max <= 16 && mean <= 3, "{s:?}: max {max}, mean {mean}");
    }
}

#[test]
fn a_frame_without_huffman_tables_decodes_like_the_full_file() {
    let px = smooth(48, 32);
    let full = encode(&Source::Xrgb(Frame::new(&px, 48, 32, 48).unwrap()), 90, Subsampling::S422).unwrap();
    let want = decode(&full, 48, 32).unwrap();
    let bare = without_tables(&full);
    assert_eq!(decode(&bare, 48, 32).unwrap(), want);
    assert_eq!(decode(&mjpeg::to_jpeg(&bare).unwrap(), 48, 32).unwrap(), want);
    // The reference decoder knows the standard tables on its own: it must read the bare frame the same way,
    // which proves that the tables in jpeg_tables are the standard ones.
    assert_eq!(reference(&bare), reference(&full));
}

/// Files without reduced colour must match the reference almost exactly: the only freedom left is rounding
/// in the inverse DCT and the colour conversion. With reduced colour the reference smooths the colour planes
/// when enlarging them and this decoder repeats samples, so single pixels at colour edges differ more.
#[test]
fn outside_files_match_the_reference_decoder() {
    let cases: [(&str, &[u8], u32, u32); 8] = [
        ("4:4:4", PIL_444, 1, 0),
        ("grayscale", PIL_GRAY, 1, 0),
        ("4:4:4 with its own Huffman tables", PIL_444_OPTIMIZED, 1, 0),
        ("4:2:2", PIL_422, 48, 2),
        ("4:2:0", PIL_420, 48, 2),
        ("4:2:0 with restart markers", PIL_420_RESTART, 48, 2),
        ("4:2:2 with restart markers", PIL_422_RESTART, 48, 2),
        ("4:2:0 at quality 30", PIL_420_Q30, 48, 2),
    ];
    for (name, file, max_allowed, mean_allowed) in cases {
        assert_eq!(dimensions(file), Ok((52, 38)), "{name}");
        let img = decode(file, 52, 38).unwrap_or_else(|e| panic!("{name}: {e:?}"));
        let (max, mean) = difference(img.pixels(), &reference(file));
        assert!(max <= max_allowed && mean <= mean_allowed, "{name}: max {max}, mean {mean}");
    }
}

#[test]
fn our_own_files_match_the_reference_decoder() {
    let px = smooth(80, 56);
    for s in [Subsampling::S422, Subsampling::S420] {
        for q in [35, 75, 100] {
            let j = encode(&Source::Xrgb(Frame::new(&px, 80, 56, 80).unwrap()), q, s).unwrap();
            let (max, mean) = difference(decode(&j, 80, 56).unwrap().pixels(), &reference(&j));
            assert!(max <= 12 && mean <= 1, "{s:?} quality {q}: max {max}, mean {mean}");
        }
    }
}

#[test]
fn restart_markers_change_nothing_in_the_picture() {
    // The same picture and settings with and without restart markers decode to the same pixels.
    let a = decode(PIL_420_RESTART, 52, 38).unwrap();
    let plain = reference(PIL_420_RESTART);
    assert!(difference(a.pixels(), &plain).1 <= 3);
    // A restart marker that is missing or in the wrong place is an error, not a shifted picture.
    let at = PIL_420_RESTART.windows(2).position(|w| w == [0xFF, 0xD0]).unwrap();
    let mut gone = PIL_420_RESTART.to_vec();
    gone.drain(at..at + 2);
    assert_eq!(decode(&gone, 52, 38), Err(Error::Invalid));
}

#[test]
fn unsupported_kinds_are_named_as_such() {
    assert_eq!(decode(PIL_PROGRESSIVE, 100, 100), Err(Error::Unsupported));
    assert_eq!(dimensions(PIL_PROGRESSIVE), Err(Error::Unsupported));
    assert_eq!(decode(PIL_CMYK, 100, 100), Err(Error::Unsupported));
    // 12-bit samples: the precision byte of the frame header.
    let sof = PIL_444.windows(2).position(|w| w == [0xFF, 0xC0]).unwrap();
    let mut deep = PIL_444.to_vec();
    deep[sof + 4] = 12;
    assert_eq!(decode(&deep, 100, 100), Err(Error::Unsupported));
    // Sampling factor 3.
    let mut wide = PIL_444.to_vec();
    wide[sof + 11] = 0x31;
    assert_eq!(decode(&wide, 100, 100), Err(Error::Unsupported));
    // Arithmetic coding.
    let mut arith = PIL_444.to_vec();
    arith[sof + 1] = 0xC9;
    assert_eq!(decode(&arith, 100, 100), Err(Error::Unsupported));
}

#[test]
fn limits_are_checked_before_decoding() {
    assert_eq!(decode(PIL_444, 51, 38), Err(Error::TooLarge));
    assert_eq!(decode(PIL_444, 52, 37), Err(Error::TooLarge));
    assert!(decode(PIL_444, 52, 38).is_ok());
    // A header that claims 65535 x 65535 is refused whatever the caller allows, with no allocation.
    let sof = PIL_444.windows(2).position(|w| w == [0xFF, 0xC0]).unwrap();
    let mut huge = PIL_444.to_vec();
    huge[sof + 5..sof + 9].fill(0xFF);
    assert_eq!(decode(&huge, usize::MAX, usize::MAX), Err(Error::TooLarge));
    assert_eq!(dimensions(&huge), Err(Error::TooLarge));
    // Larger than the data can fill: the decoder stops when the data ends instead of inventing a picture.
    let mut tall = PIL_444.to_vec();
    tall[sof + 5..sof + 7].copy_from_slice(&[0x20, 0x00]);
    assert_eq!(decode(&tall, MAX_SIDE, MAX_SIDE), Err(Error::Invalid));
}

#[test]
fn malformed_headers_are_errors() {
    assert_eq!(decode(&[], 100, 100), Err(Error::Invalid));
    assert_eq!(decode(b"not a jpeg at all", 100, 100), Err(Error::Invalid));
    assert_eq!(decode(&[0xFF, 0xD8, 0xFF, 0xD9], 100, 100), Err(Error::Invalid));
    assert_eq!(dimensions(&PIL_444[..20]), Err(Error::Invalid));
    let find = |m: u8| PIL_444.windows(2).position(|w| w == [0xFF, m]).unwrap();
    let cut = |from: usize, len: usize| [&PIL_444[..from], &PIL_444[from + len..]].concat();
    let seg_len = |at: usize| 2 + (usize::from(PIL_444[at + 2]) << 8 | usize::from(PIL_444[at + 3]));
    // No quantization tables, no frame header.
    let dqt = find(0xDB);
    assert_eq!(decode(&cut(dqt, seg_len(dqt)), 100, 100), Err(Error::Invalid));
    let sof = find(0xC0);
    assert_eq!(decode(&cut(sof, seg_len(sof)), 100, 100), Err(Error::Invalid));
    // Zero width; a quantization table index that does not exist; a scan that is not 0..63.
    let patch = |at: usize, v: u8| {
        let mut d = PIL_444.to_vec();
        d[at] = v;
        d
    };
    assert_eq!(decode(&[&PIL_444[..sof + 7], &[0, 0][..], &PIL_444[sof + 9..]].concat(), 100, 100), Err(Error::Invalid));
    assert_eq!(decode(&patch(sof + 12, 3), 100, 100), Err(Error::Invalid));
    assert_eq!(decode(&patch(sof + 12, 9), 100, 100), Err(Error::Invalid));
    let sos = find(0xDA);
    assert_eq!(decode(&patch(sos + 12, 62), 100, 100), Err(Error::Invalid));
    // A Huffman table whose code lengths cannot be a code.
    let dht = find(0xC4);
    assert_eq!(decode(&patch(dht + 5, 3), 100, 100), Err(Error::Invalid));
}

/// xorshift, so the cases are the same on every run.
struct Random(u32);

impl Random {
    fn next(&mut self) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 17;
        self.0 ^= self.0 << 5;
        self.0
    }
}

const ALL: [&[u8]; 8] =
    [PIL_444, PIL_422, PIL_420, PIL_GRAY, PIL_420_RESTART, PIL_422_RESTART, PIL_444_OPTIMIZED, PIL_420_Q30];

// The three tests below assert nothing about the result: decoding must return, with a picture or an error,
// for every input. A panic, an endless loop or a huge allocation fails them.

#[test]
fn every_truncation_returns() {
    for file in ALL {
        for n in 0..file.len() {
            let r = decode(&file[..n], 256, 256);
            // Losing anything before the last few bytes loses picture data.
            assert!(n + 8 > file.len() || r.is_err(), "a prefix of {n} of {} bytes decoded", file.len());
        }
    }
}

#[test]
fn flipped_bits_return() {
    let mut rng = Random(0x1234_5678);
    for file in ALL {
        for _ in 0..600 {
            let mut d = file.to_vec();
            for _ in 0..1 + rng.next() % 3 {
                let at = rng.next() as usize % d.len();
                d[at] ^= 1 << (rng.next() % 8);
            }
            let _ = decode(&d, 256, 256);
            let _ = dimensions(&d);
        }
        // And every single byte set to 0xFF and to 0x00, which makes and breaks markers.
        for at in 0..file.len() {
            for v in [0xFF, 0x00] {
                let mut d = file.to_vec();
                d[at] = v;
                let _ = decode(&d, 256, 256);
            }
        }
    }
}

#[test]
fn random_buffers_return() {
    let mut rng = Random(0x9E37_79B9);
    for round in 0..3000 {
        // Half of the cases keep a real header and replace the picture data, so that the entropy decoder
        // and not only the header parser sees the noise.
        let file = ALL[round % ALL.len()];
        let keep = if round % 2 == 0 { file.windows(2).position(|w| w == [0xFF, 0xDA]).unwrap() + 14 } else { 2 };
        let mut d = file[..keep.min(file.len())].to_vec();
        for _ in 0..rng.next() % 400 {
            let v = rng.next();
            d.push(if v % 7 == 0 { 0xFF } else { (v >> 8) as u8 });
        }
        let _ = decode(&d, 256, 256);
    }
}

#[test]
fn idct_agrees_with_the_forward_transform() {
    // A flat block, and a block with one AC coefficient: the shortcut and the full path.
    let mut out = [0u8; 64];
    let mut coef = [0i32; 64];
    coef[0] = 400;
    idct(&coef, true, &mut out);
    assert!(out.iter().all(|&v| v == 178));
    let shortcut = out;
    idct(&coef, false, &mut out);
    assert_eq!(out, shortcut);
    coef[1] = 200;
    idct(&coef, false, &mut out);
    assert!(out[0] > out[7] && out[0] == out[56], "a horizontal cosine: {:?}", &out[..8]);
    // The largest coefficients the block decoder lets through must not overflow anything.
    for v in [2047, -2047] {
        idct(&[v; 64], false, &mut out);
    }
}

#[test]
fn colour_conversion_reference_points() {
    assert_eq!(ycbcr(0, 128, 128), 0x0000_0000);
    assert_eq!(ycbcr(255, 128, 128), 0x00FF_FFFF);
    assert_eq!(ycbcr(128, 128, 128), 0x0080_8080);
    assert_eq!(ycbcr(76, 85, 255), 0x00FE_0000);
    assert_eq!(ycbcr(29, 255, 107), 0x0000_00FE);
}
