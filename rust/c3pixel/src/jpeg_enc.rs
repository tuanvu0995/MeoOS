//! Baseline JPEG encoder: XRGB8888 or YUY2 in, a JFIF file out. Written for photos, so it favours being
//! correct and small over being fast.
//!
//! What it writes: 8-bit baseline sequential DCT (SOF0), three components (Y, Cb, Cr), colour subsampled
//! 4:2:2 or 4:2:0, the quantization tables of the JPEG specification scaled by a quality from 1 to 100 (the
//! scaling libjpeg uses), the specification's standard Huffman tables, no restart markers. Any JPEG reader
//! opens the result.
//!
//! How: the picture is first turned into a full-size Y plane and half-width Cb and Cr planes in the JFIF
//! colour space (BT.601, full range); YUY2 input is limited range and is stretched, not converted through
//! RGB. Blocks at the right and bottom edges repeat the last column and row. The DCT is the accurate integer
//! one (Loeffler, Ligtenberg and Moschytz, 13-bit constants). Integer arithmetic only.
//!
//! Memory: the planes (2 bytes per pixel) plus the output.

use crate::frame::Frame;
use crate::jpeg_tables::{HuffSpec, AC_CHROMA, AC_LUMA, DC_CHROMA, DC_LUMA, QUANT_CHROMA, QUANT_LUMA, ZIGZAG};
use crate::yuv::Yuy2;
use alloc::vec::Vec;

/// Why a picture was not encoded.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// A side is longer than 65535 pixels, the limit of the format.
    TooLarge,
}

/// How the colour planes are reduced.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Subsampling {
    /// Half the width, full height: what YUY2 already is, so nothing is lost from a webcam frame.
    S422,
    /// Half the width, half the height: smaller files.
    S420,
}

/// The picture to encode.
#[derive(Clone, Copy)]
pub enum Source<'a> {
    Xrgb(Frame<'a>),
    Yuy2(Yuy2<'a>),
}

/// Encode `src`. `quality` is 1 (smallest) to 100 (best) and is clamped to that range; 85 to 92 suits photos.
pub fn encode(src: &Source, quality: u8, subsampling: Subsampling) -> Result<Vec<u8>, Error> {
    let planes = match src {
        Source::Xrgb(f) => Planes::from_xrgb(f),
        Source::Yuy2(y) => Planes::from_yuy2(y),
    };
    if planes.w > 0xFFFF || planes.h > 0xFFFF {
        return Err(Error::TooLarge);
    }
    let q = [quant_table(&QUANT_LUMA, quality), quant_table(&QUANT_CHROMA, quality)];
    let mut out = Vec::with_capacity(planes.w * planes.h / 4 + 1024);
    write_headers(&mut out, &planes, &q, subsampling);
    let dc = [Huffman::new(&DC_LUMA), Huffman::new(&DC_CHROMA)];
    let ac = [Huffman::new(&AC_LUMA), Huffman::new(&AC_CHROMA)];
    let mut bits = BitWriter { out: &mut out, acc: 0, n: 0 };
    let mut pred = [0i32; 3];
    let mcu_h = if subsampling == Subsampling::S420 { 16 } else { 8 };
    let mut block = [0i32; 64];
    for my in (0..planes.h).step_by(mcu_h) {
        for mx in (0..planes.w).step_by(16) {
            for by in (0..mcu_h).step_by(8) {
                for bx in [0, 8] {
                    planes.luma_block(mx + bx, my + by, &mut block);
                    encode_block(&mut bits, &mut block, &q[0], &mut pred[0], &dc[0], &ac[0]);
                }
            }
            for c in 0..2 {
                planes.chroma_block(c, mx / 2, my, subsampling, &mut block);
                encode_block(&mut bits, &mut block, &q[1], &mut pred[1 + c], &dc[1], &ac[1]);
            }
        }
    }
    bits.finish();
    out.extend_from_slice(&[0xFF, 0xD9]);
    Ok(out)
}

/// Y at full size, Cb and Cr at half width (rounded up) and full height, JFIF full range.
struct Planes {
    w: usize,
    h: usize,
    cw: usize,
    y: Vec<u8>,
    c: [Vec<u8>; 2],
}

fn clamp8(v: i32) -> u8 {
    v.clamp(0, 255) as u8
}

impl Planes {
    fn from_xrgb(f: &Frame) -> Planes {
        let (w, h) = (f.width(), f.height());
        let cw = w.div_ceil(2);
        let mut y = Vec::with_capacity(w * h);
        let mut cb = Vec::with_capacity(cw * h);
        let mut cr = Vec::with_capacity(cw * h);
        for row in 0..h {
            for pair in f.row(row).chunks(2) {
                let (mut sb, mut sr) = (0i32, 0i32);
                for p in pair {
                    let (r, g, b) = (((p >> 16) & 0xFF) as i32, ((p >> 8) & 0xFF) as i32, (p & 0xFF) as i32);
                    y.push(clamp8((19595 * r + 38470 * g + 7471 * b + 32768) >> 16));
                    sb += -11059 * r - 21709 * g + 32768 * b;
                    sr += 32768 * r - 27439 * g - 5329 * b;
                }
                let n = pair.len() as i32;
                cb.push(clamp8(((sb / n + 32768) >> 16) + 128));
                cr.push(clamp8(((sr / n + 32768) >> 16) + 128));
            }
        }
        Planes { w, h, cw, y, c: [cb, cr] }
    }

    fn from_yuy2(src: &Yuy2) -> Planes {
        let (w, h) = (src.width(), src.height());
        // Limited range (16..235, 16..240) to full range: scale by 255/219 and 255/224, rounded.
        let luma = |v: u8| clamp8(((i32::from(v) - 16) * 255 + 109) / 219);
        let chroma = |v: u8| clamp8(((i32::from(v) - 128) * 255 + if v >= 128 { 112 } else { -112 }) / 224 + 128);
        let mut y = Vec::with_capacity(w * h);
        let mut cb = Vec::with_capacity(w / 2 * h);
        let mut cr = Vec::with_capacity(w / 2 * h);
        for row in 0..h {
            for q in src.row(row).chunks_exact(4) {
                y.push(luma(q[0]));
                y.push(luma(q[2]));
                cb.push(chroma(q[1]));
                cr.push(chroma(q[3]));
            }
        }
        Planes { w, h, cw: w / 2, y, c: [cb, cr] }
    }

    /// The 8 x 8 luma block whose top left pixel is (x0, y0), level-shifted to -128..127.
    fn luma_block(&self, x0: usize, y0: usize, out: &mut [i32; 64]) {
        for j in 0..8 {
            let row = (y0 + j).min(self.h - 1) * self.w;
            for i in 0..8 {
                out[j * 8 + i] = i32::from(self.y[row + (x0 + i).min(self.w - 1)]) - 128;
            }
        }
    }

    /// The 8 x 8 block of colour plane `c` for the MCU whose colour column starts at `cx0` and whose top
    /// picture row is `y0`. With 4:2:0 each sample is the average of two rows.
    fn chroma_block(&self, c: usize, cx0: usize, y0: usize, s: Subsampling, out: &mut [i32; 64]) {
        let plane = &self.c[c];
        let at = |x: usize, y: usize| i32::from(plane[y.min(self.h - 1) * self.cw + x.min(self.cw - 1)]);
        for j in 0..8 {
            for i in 0..8 {
                out[j * 8 + i] = match s {
                    Subsampling::S422 => at(cx0 + i, y0 + j),
                    Subsampling::S420 => (at(cx0 + i, y0 + 2 * j) + at(cx0 + i, y0 + 2 * j + 1) + 1) / 2,
                } - 128;
            }
        }
    }
}

/// The table for `quality`, row-major, each entry 1 to 255.
fn quant_table(base: &[u8; 64], quality: u8) -> [u8; 64] {
    let q = u32::from(quality.clamp(1, 100));
    let scale = if q < 50 { 5000 / q } else { 200 - 2 * q };
    let mut t = [0u8; 64];
    for (o, &b) in t.iter_mut().zip(base) {
        *o = ((u32::from(b) * scale + 50) / 100).clamp(1, 255) as u8;
    }
    t
}

fn write_headers(out: &mut Vec<u8>, p: &Planes, q: &[[u8; 64]; 2], s: Subsampling) {
    out.extend_from_slice(&[0xFF, 0xD8]);
    // JFIF 1.01, no density, no thumbnail.
    out.extend_from_slice(&[0xFF, 0xE0, 0, 16, b'J', b'F', b'I', b'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0]);
    for (id, table) in q.iter().enumerate() {
        out.extend_from_slice(&[0xFF, 0xDB, 0, 67, id as u8]);
        out.extend(ZIGZAG.iter().map(|&z| table[usize::from(z)]));
    }
    let luma_sampling = if s == Subsampling::S420 { 0x22 } else { 0x21 };
    out.extend_from_slice(&[0xFF, 0xC0, 0, 17, 8, (p.h >> 8) as u8, p.h as u8, (p.w >> 8) as u8, p.w as u8, 3]);
    out.extend_from_slice(&[1, luma_sampling, 0, 2, 0x11, 1, 3, 0x11, 1]);
    crate::jpeg_tables::push_dht(out);
    out.extend_from_slice(&[0xFF, 0xDA, 0, 12, 3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0]);
}

/// Code and length for every symbol of one Huffman table.
struct Huffman {
    code: [u16; 256],
    len: [u8; 256],
}

impl Huffman {
    fn new(spec: &HuffSpec) -> Huffman {
        let mut h = Huffman { code: [0; 256], len: [0; 256] };
        let mut code = 0u16;
        let mut k = 0;
        for (i, &count) in spec.bits.iter().enumerate() {
            for _ in 0..count {
                let sym = usize::from(spec.values[k]);
                h.code[sym] = code;
                h.len[sym] = i as u8 + 1;
                code += 1;
                k += 1;
            }
            code <<= 1;
        }
        h
    }
}

/// Entropy-coded bits, most significant first, with a zero byte stuffed after every 0xFF.
struct BitWriter<'a> {
    out: &'a mut Vec<u8>,
    acc: u32,
    n: u32,
}

impl BitWriter<'_> {
    /// Append the low `len` bits of `value` (`len` is at most 16).
    fn put(&mut self, value: u32, len: u32) {
        self.acc = (self.acc << len) | (value & ((1 << len) - 1));
        self.n += len;
        while self.n >= 8 {
            let byte = (self.acc >> (self.n - 8)) as u8;
            self.out.push(byte);
            if byte == 0xFF {
                self.out.push(0);
            }
            self.n -= 8;
        }
    }

    fn symbol(&mut self, h: &Huffman, sym: u8) {
        self.put(u32::from(h.code[usize::from(sym)]), u32::from(h.len[usize::from(sym)]));
    }

    /// Pad the last byte with ones.
    fn finish(&mut self) {
        if self.n > 0 {
            self.put(0x7F, 8 - self.n);
        }
    }
}

/// Number of bits needed for `v`, and `v` in the form the format stores (negative values minus one).
fn magnitude(v: i32) -> (u32, u32) {
    let size = 32 - v.unsigned_abs().leading_zeros();
    (size, if v < 0 { (v - 1) as u32 } else { v as u32 })
}

fn encode_block(w: &mut BitWriter, b: &mut [i32; 64], q: &[u8; 64], pred: &mut i32, dc: &Huffman, ac: &Huffman) {
    fdct(b);
    // The DCT output is 8 times the true coefficient: divide by 8 * q, rounding to nearest.
    for (v, &qv) in b.iter_mut().zip(q) {
        let d = i32::from(qv) * 8;
        let r = if *v < 0 { -((d / 2 - *v) / d) } else { (*v + d / 2) / d };
        *v = r.clamp(-1023, 1023); // what the standard Huffman tables can express
    }
    let (size, bits) = magnitude(b[0] - *pred);
    *pred = b[0];
    w.symbol(dc, size as u8);
    w.put(bits, size);
    let mut run = 0u8;
    for &z in &ZIGZAG[1..] {
        let v = b[usize::from(z)];
        if v == 0 {
            run += 1;
            continue;
        }
        while run >= 16 {
            w.symbol(ac, 0xF0);
            run -= 16;
        }
        let (size, bits) = magnitude(v);
        w.symbol(ac, run << 4 | size as u8);
        w.put(bits, size);
        run = 0;
    }
    if run > 0 {
        w.symbol(ac, 0x00);
    }
}

const CONST_BITS: i32 = 13;
const PASS1_BITS: i32 = 2;

fn descale(v: i32, n: i32) -> i32 {
    (v + (1 << (n - 1))) >> n
}

/// One pass of the forward DCT over the eight values `d[at(0)] .. d[at(7)]`. The first pass (rows) leaves its
/// output scaled up by `PASS1_BITS` for precision; the second (columns) removes that again.
fn fdct_pass(d: &mut [i32; 64], at: impl Fn(usize) -> usize, first: bool) {
    let v = |i: usize| d[at(i)];
    let (t0, t7, t1, t6) = (v(0) + v(7), v(0) - v(7), v(1) + v(6), v(1) - v(6));
    let (t2, t5, t3, t4) = (v(2) + v(5), v(2) - v(5), v(3) + v(4), v(3) - v(4));
    let (t10, t13, t11, t12) = (t0 + t3, t0 - t3, t1 + t2, t1 - t2);
    let shift = if first { CONST_BITS - PASS1_BITS } else { CONST_BITS + PASS1_BITS };
    let mut o = [0i32; 8];
    if first {
        o[0] = (t10 + t11) << PASS1_BITS;
        o[4] = (t10 - t11) << PASS1_BITS;
    } else {
        o[0] = descale(t10 + t11, PASS1_BITS);
        o[4] = descale(t10 - t11, PASS1_BITS);
    }
    let z1 = (t12 + t13) * 4433;
    o[2] = descale(z1 + t13 * 6270, shift);
    o[6] = descale(z1 - t12 * 15137, shift);
    let (z1, z2, z3, z4) = (t4 + t7, t5 + t6, t4 + t6, t5 + t7);
    let z5 = (z3 + z4) * 9633;
    let (t4, t5, t6, t7) = (t4 * 2446, t5 * 16819, t6 * 25172, t7 * 12299);
    let (z1, z2) = (z1 * -7373, z2 * -20995);
    let (z3, z4) = (z3 * -16069 + z5, z4 * -3196 + z5);
    o[7] = descale(t4 + z1 + z3, shift);
    o[5] = descale(t5 + z2 + z4, shift);
    o[3] = descale(t6 + z2 + z3, shift);
    o[1] = descale(t7 + z1 + z4, shift);
    for (i, value) in o.into_iter().enumerate() {
        d[at(i)] = value;
    }
}

/// Forward 8 x 8 DCT in place. Input -128..127; output is the DCT coefficient times 8.
fn fdct(d: &mut [i32; 64]) {
    for r in 0..8 {
        fdct_pass(d, |i| r * 8 + i, true);
    }
    for c in 0..8 {
        fdct_pass(d, |i| i * 8 + c, false);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn dct_of_a_flat_block_is_only_dc() {
        let mut b = [100i32; 64];
        fdct(&mut b);
        // True DC = 8 * mean = 800, and the output is scaled by 8.
        assert_eq!(b[0], 6400);
        assert!(b[1..].iter().all(|&v| v == 0));
    }

    #[test]
    fn dct_matches_the_definition() {
        // cos((2x+1) * pi / 16) in 1/16384 units for u = 1: checks one AC coefficient against the formula
        // F(1,0) = 1/4 * C(1) * C(0) * sum f(x,y) cos((2x+1)pi/16), with f(x,y) = that cosine itself.
        let cos1 = [16069, 13623, 9102, 3196, -3196, -9102, -13623, -16069];
        let mut b = [0i32; 64];
        for y in 0..8 {
            for x in 0..8 {
                b[y * 8 + x] = cos1[x] * 100 / 16384;
            }
        }
        let exact: i64 = (0..8).map(|x| i64::from(cos1[x] * 100 / 16384) * i64::from(cos1[x])).sum::<i64>() * 8;
        // exact / 16384 = sum f * cos; F = 1/4 * 1/sqrt(2) * that; times 8 for the output scale.
        let want = exact * 2 * 11585 / 16384 / 16384;
        fdct(&mut b);
        assert!((i64::from(b[1]) - want).abs() <= 8, "got {}, want {want}", b[1]);
        assert!(b[8].abs() <= 2 && b[9].abs() <= 2);
    }

    #[test]
    fn quality_scales_the_tables() {
        assert_eq!(quant_table(&QUANT_LUMA, 50), QUANT_LUMA);
        assert!(quant_table(&QUANT_LUMA, 100).iter().all(|&v| v == 1));
        assert_eq!(quant_table(&QUANT_LUMA, 0), quant_table(&QUANT_LUMA, 1));
        assert_eq!(quant_table(&QUANT_LUMA, 200), quant_table(&QUANT_LUMA, 100));
        assert_eq!(quant_table(&QUANT_LUMA, 75)[0], 8);
        assert!(quant_table(&QUANT_CHROMA, 1).iter().all(|&v| v == 255));
    }

    #[test]
    fn magnitudes() {
        assert_eq!(magnitude(0), (0, 0));
        assert_eq!(magnitude(1), (1, 1));
        assert_eq!(magnitude(-1).0, 1);
        assert_eq!(magnitude(-1).1 & 1, 0);
        assert_eq!(magnitude(5), (3, 5));
        assert_eq!(magnitude(-5).1 & 7, 2);
        assert_eq!(magnitude(1023).0, 10);
        assert_eq!(magnitude(-1024).0, 11);
    }

    #[test]
    fn bit_writer_stuffs_ff_and_pads_with_ones() {
        let mut out = Vec::new();
        let mut w = BitWriter { out: &mut out, acc: 0, n: 0 };
        w.put(0xFF, 8);
        w.put(0b101, 3);
        w.finish();
        assert_eq!(out, [0xFF, 0x00, 0b1011_1111]);
    }

    fn gradient(w: usize, h: usize) -> Vec<u32> {
        (0..w * h).map(|i| crate::xrgb::pack((i % w * 255 / w) as u8, (i / w * 255 / h) as u8, 90)).collect()
    }

    /// The marker segments of a file up to the scan: (marker, payload length).
    fn segments(jpeg: &[u8]) -> Vec<(u8, usize)> {
        let mut v = Vec::new();
        let mut i = 2;
        loop {
            assert_eq!(jpeg[i], 0xFF);
            let len = usize::from(jpeg[i + 2]) << 8 | usize::from(jpeg[i + 3]);
            v.push((jpeg[i + 1], len));
            if jpeg[i + 1] == 0xDA {
                return v;
            }
            i += 2 + len;
        }
    }

    #[test]
    fn file_structure() {
        let px = gradient(33, 17);
        let src = Source::Xrgb(Frame::new(&px, 33, 17, 33).unwrap());
        for s in [Subsampling::S422, Subsampling::S420] {
            let j = encode(&src, 80, s).unwrap();
            assert_eq!(&j[..2], &[0xFF, 0xD8]);
            assert_eq!(&j[j.len() - 2..], &[0xFF, 0xD9]);
            assert_eq!(segments(&j), [(0xE0, 16), (0xDB, 67), (0xDB, 67), (0xC0, 17), (0xC4, 418), (0xDA, 12)]);
            let sof = j.windows(2).position(|w| w == [0xFF, 0xC0]).unwrap();
            assert_eq!(&j[sof + 5..sof + 9], &[0, 17, 0, 33], "height then width");
            assert_eq!(j[sof + 11], if s == Subsampling::S420 { 0x22 } else { 0x21 });
            // No marker inside the entropy-coded data: every 0xFF there is followed by 0x00.
            let scan = j.windows(2).position(|w| w == [0xFF, 0xDA]).unwrap() + 14;
            for w in j[scan..j.len() - 2].windows(2) {
                assert!(w[0] != 0xFF || w[1] == 0x00);
            }
        }
    }

    #[test]
    fn higher_quality_and_denser_colour_make_larger_files() {
        let px: Vec<u32> = (0..64 * 64u32).map(|i| i.wrapping_mul(2_654_435_761) >> 8).collect();
        let src = Source::Xrgb(Frame::new(&px, 64, 64, 64).unwrap());
        let low = encode(&src, 20, Subsampling::S420).unwrap().len();
        let high = encode(&src, 90, Subsampling::S420).unwrap().len();
        let dense = encode(&src, 90, Subsampling::S422).unwrap().len();
        assert!(low < high && high < dense, "{low} {high} {dense}");
    }

    #[test]
    fn a_flat_picture_is_tiny_and_sizes_one_by_one_work() {
        let px = vec![0x0080_8080u32; 640 * 480];
        let j = encode(&Source::Xrgb(Frame::new(&px, 640, 480, 640).unwrap()), 90, Subsampling::S422).unwrap();
        assert!(j.len() < 8000, "{}", j.len());
        let one = [0x00FF_0000u32];
        assert!(encode(&Source::Xrgb(Frame::new(&one, 1, 1, 1).unwrap()), 90, Subsampling::S420).is_ok());
    }

    #[test]
    fn yuy2_input_is_stretched_to_full_range() {
        let data = [16u8, 128, 235, 128, 126, 16, 126, 240];
        let p = Planes::from_yuy2(&Yuy2::packed(&data, 4, 1).unwrap());
        assert_eq!(p.y, [0, 255, 128, 128]);
        assert_eq!((p.c[0][0], p.c[1][0]), (128, 128));
        assert_eq!((p.c[0][1], p.c[1][1]), (0, 255));
        assert!(encode(&Source::Yuy2(Yuy2::packed(&data, 4, 1).unwrap()), 90, Subsampling::S422).is_ok());
    }

    #[test]
    fn sides_over_65535_are_refused() {
        let px = vec![0u32; 65536];
        let wide = Source::Xrgb(Frame::new(&px, 65536, 1, 65536).unwrap());
        assert_eq!(encode(&wide, 90, Subsampling::S422), Err(Error::TooLarge));
    }
}
