//! Baseline JPEG decoder: a JPEG file or a webcam MJPEG frame in, XRGB8888 out. Written here, with no
//! dependency, because a webcam only ever sends baseline JPEG and a general decoder is ten times the size of
//! the rest of this crate.
//!
//! Supported: baseline and extended sequential DCT with Huffman coding (SOF0, SOF1), 8 bits per sample;
//! one component (grayscale) or three (YCbCr) in one interleaved scan, each component sampled 1 or 2 times
//! in each direction (so 4:4:4, 4:2:2, 4:2:0 and 4:4:0); restart markers; frames without Huffman tables,
//! which get the standard ones (see `mjpeg`). Colour is JFIF YCbCr (BT.601, full range); reduced colour
//! planes are enlarged by repeating samples.
//!
//! Photos go through the child module `photo`, which handles more kinds of files and larger ones.
//!
//! Not supported here, reported as `Error::Unsupported`: progressive, lossless and arithmetic-coded files, 12-bit
//! samples, four components (CMYK), sampling factors above 2, and scans that hold only some of the
//! components.
//!
//! **The input is untrusted** (it comes from a USB device or a file). Every length, table index, sampling
//! factor and size is checked; a damaged file gives an error or a picture, never a panic; the work is bounded
//! by the picture's size, which is limited to `MAX_SIDE` and to the caller's own limit before any pixel
//! memory is requested; data that ends early stops the decoder at once. Integer arithmetic only.

use crate::frame::Image;
use crate::jpeg_tables::{HuffSpec, AC_CHROMA, AC_LUMA, DC_CHROMA, DC_LUMA, ZIGZAG};
use alloc::boxed::Box;
use alloc::vec::Vec;

pub mod photo;

/// The largest width or height the decoder accepts, whatever the caller allows.
pub const MAX_SIDE: usize = 8192;

/// Why a picture was not decoded.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// Not a JPEG image, or damaged: a malformed header, a missing table, data that ends early.
    Invalid,
    /// A valid JPEG of a kind this decoder does not handle (see the module description).
    Unsupported,
    /// Wider or higher than the caller's limit or `MAX_SIDE`, or there is no memory for it.
    TooLarge,
}

/// Width and height of the picture, read from the headers only.
pub fn dimensions(data: &[u8]) -> Result<(usize, usize), Error> {
    let h = Header::parse(data, true)?;
    Ok((h.width, h.height))
}

/// Decode a picture of at most `max_width` by `max_height` pixels.
pub fn decode(data: &[u8], max_width: usize, max_height: usize) -> Result<Image, Error> {
    let h = Header::parse(data, false)?;
    if h.width > max_width || h.height > max_height {
        return Err(Error::TooLarge);
    }
    let planes = h.decode_scan(data)?;
    h.to_xrgb(&planes)
}

#[derive(Clone, Copy, Default)]
struct Component {
    id: u8,
    /// Sampling factors, 1 or 2.
    h: usize,
    v: usize,
    /// Index of its quantization table, and of its Huffman tables once the scan header is read.
    quant: usize,
    dc: usize,
    ac: usize,
}

/// A Huffman table prepared for decoding: codes of up to `LOOK` bits are found with one table lookup, longer
/// ones by comparing against the largest code of each length.
struct Huffman {
    /// Indexed by the next `LOOK` bits: `length << 8 | symbol`, or 0 when the code is longer.
    look: [u16; 1 << LOOK],
    /// Per code length 1 to 16: the largest code (-1 when there is none), the smallest code and the index of
    /// its symbol.
    max_code: [i32; 17],
    min_code: [i32; 17],
    first: [usize; 17],
    symbols: [u8; 256],
    count: usize,
}

const LOOK: u32 = 9;

impl Huffman {
    /// From the 16 counts and the symbols of a DHT segment. None when the counts do not describe a code.
    fn new(bits: &[u8], symbols: &[u8]) -> Option<Box<Huffman>> {
        let count: usize = bits.iter().map(|&b| usize::from(b)).sum();
        if bits.len() != 16 || count > 256 || symbols.len() < count {
            return None;
        }
        let mut t = Box::new(Huffman {
            look: [0; 1 << LOOK],
            max_code: [-1; 17],
            min_code: [0; 17],
            first: [0; 17],
            symbols: [0; 256],
            count,
        });
        t.symbols[..count].copy_from_slice(&symbols[..count]);
        let (mut code, mut k) = (0i32, 0usize);
        for len in 1..=16usize {
            let n = i32::from(bits[len - 1]);
            t.min_code[len] = code;
            t.first[len] = k;
            if n > 0 {
                if code + n > 1 << len {
                    return None;
                }
                t.max_code[len] = code + n - 1;
                if len <= LOOK as usize {
                    for c in code..code + n {
                        let entry = (len as u16) << 8 | u16::from(t.symbols[k + (c - code) as usize]);
                        let lo = (c as usize) << (LOOK as usize - len);
                        t.look[lo..lo + (1 << (LOOK as usize - len))].fill(entry);
                    }
                }
            }
            code = (code + n) << 1;
            k += n as usize;
        }
        Some(t)
    }

    fn standard(spec: &HuffSpec) -> Option<Box<Huffman>> {
        Huffman::new(&spec.bits, spec.values)
    }
}

/// Everything the headers say, up to the first byte of compressed data.
struct Header {
    width: usize,
    height: usize,
    ncomp: usize,
    comp: [Component; 3],
    /// Quantization tables in zigzag order, as stored; `quant_set` tells which exist.
    quant: [[u16; 64]; 4],
    quant_set: [bool; 4],
    dc: [Option<Box<Huffman>>; 4],
    ac: [Option<Box<Huffman>>; 4],
    /// MCUs between restart markers, 0 = none.
    restart: usize,
    /// Offset of the compressed data.
    scan: usize,
}

fn be16(b: &[u8]) -> usize {
    usize::from(b[0]) << 8 | usize::from(b[1])
}

impl Header {
    fn empty() -> Header {
        Header {
            width: 0,
            height: 0,
            ncomp: 0,
            comp: [Component::default(); 3],
            quant: [[0; 64]; 4],
            quant_set: [false; 4],
            dc: [None, None, None, None],
            ac: [None, None, None, None],
            restart: 0,
            scan: 0,
        }
    }

    /// Walk the marker segments. With `size_only` the walk ends at the frame header.
    fn parse(data: &[u8], size_only: bool) -> Result<Header, Error> {
        if data.len() < 4 || data[..2] != [0xFF, 0xD8] {
            return Err(Error::Invalid);
        }
        let mut h = Header::empty();
        let mut i = 2;
        loop {
            if data.get(i) != Some(&0xFF) {
                return Err(Error::Invalid);
            }
            while data.get(i + 1) == Some(&0xFF) {
                i += 1;
            }
            let marker = *data.get(i + 1).ok_or(Error::Invalid)?;
            if matches!(marker, 0x00 | 0x01 | 0xD0..=0xD9) {
                return Err(Error::Invalid); // no segment of these belongs before the scan
            }
            let head = data.get(i + 2..i + 4).ok_or(Error::Invalid)?;
            let len = be16(head);
            if len < 2 {
                return Err(Error::Invalid);
            }
            let body = data.get(i + 4..i + 2 + len).ok_or(Error::Invalid)?;
            i += 2 + len;
            match marker {
                0xC0 | 0xC1 => {
                    h.frame(body, MAX_SIDE)?;
                    if size_only {
                        return Ok(h);
                    }
                }
                // Progressive, lossless, arithmetic: real JPEG, but not for this decoder.
                0xC2 | 0xC3 | 0xC5..=0xC7 | 0xC9..=0xCB | 0xCD..=0xCF | 0xCC => return Err(Error::Unsupported),
                0xC4 => h.huffman(body)?,
                0xDB => h.quantization(body)?,
                0xDD => {
                    if body.len() != 2 {
                        return Err(Error::Invalid);
                    }
                    h.restart = be16(body);
                }
                0xDA => {
                    h.scan_header(body)?;
                    h.scan = i;
                    return Ok(h);
                }
                _ => {} // APPn, COM and anything else with a length: skipped
            }
        }
    }

    fn frame(&mut self, b: &[u8], max_side: usize) -> Result<(), Error> {
        if self.ncomp != 0 || b.len() < 6 {
            return Err(Error::Invalid);
        }
        if b[0] != 8 {
            return Err(Error::Unsupported);
        }
        let (height, width, n) = (be16(&b[1..]), be16(&b[3..]), usize::from(b[5]));
        if width == 0 || height == 0 || b.len() != 6 + 3 * n {
            return Err(Error::Invalid);
        }
        if width > max_side || height > max_side {
            return Err(Error::TooLarge);
        }
        if n != 1 && n != 3 {
            return Err(if n == 4 { Error::Unsupported } else { Error::Invalid });
        }
        for (c, spec) in self.comp.iter_mut().zip(b[6..].chunks_exact(3)) {
            let (h, v, q) = (usize::from(spec[1] >> 4), usize::from(spec[1] & 15), usize::from(spec[2]));
            if h == 0 || v == 0 || q > 3 {
                return Err(Error::Invalid);
            }
            if h > 2 || v > 2 {
                return Err(Error::Unsupported);
            }
            *c = Component { id: spec[0], h, v, quant: q, dc: 0, ac: 0 };
        }
        if n == 1 {
            // A single component is never interleaved: its sampling factors mean nothing.
            self.comp[0].h = 1;
            self.comp[0].v = 1;
        }
        (self.width, self.height, self.ncomp) = (width, height, n);
        Ok(())
    }

    fn quantization(&mut self, mut b: &[u8]) -> Result<(), Error> {
        while let Some((&pt, rest)) = b.split_first() {
            let (wide, id) = (pt >> 4, usize::from(pt & 15));
            let size = if wide == 1 { 128 } else { 64 };
            if wide > 1 || id > 3 || rest.len() < size {
                return Err(Error::Invalid);
            }
            for (k, q) in self.quant[id].iter_mut().enumerate() {
                *q = if wide == 1 { be16(&rest[2 * k..]) as u16 } else { u16::from(rest[k]) };
            }
            self.quant_set[id] = true;
            b = &rest[size..];
        }
        Ok(())
    }

    fn huffman(&mut self, mut b: &[u8]) -> Result<(), Error> {
        while let Some((&tc, rest)) = b.split_first() {
            let (class, id) = (tc >> 4, usize::from(tc & 15));
            if class > 1 || id > 3 || rest.len() < 16 {
                return Err(Error::Invalid);
            }
            let count: usize = rest[..16].iter().map(|&n| usize::from(n)).sum();
            let symbols = rest.get(16..16 + count).ok_or(Error::Invalid)?;
            let table = Huffman::new(&rest[..16], symbols).ok_or(Error::Invalid)?;
            if class == 0 {
                self.dc[id] = Some(table);
            } else {
                self.ac[id] = Some(table);
            }
            b = &rest[16 + count..];
        }
        Ok(())
    }

    fn scan_header(&mut self, b: &[u8]) -> Result<(), Error> {
        if self.ncomp == 0 || b.is_empty() {
            return Err(Error::Invalid);
        }
        let n = usize::from(b[0]);
        if b.len() != 4 + 2 * n {
            return Err(Error::Invalid);
        }
        if n != self.ncomp {
            return Err(Error::Unsupported); // one scan per component: legal, rare, not handled
        }
        for (c, spec) in self.comp[..n].iter_mut().zip(b[1..].chunks_exact(2)) {
            if spec[0] != c.id {
                return Err(Error::Unsupported);
            }
            (c.dc, c.ac) = (usize::from(spec[1] >> 4), usize::from(spec[1] & 15));
            if c.dc > 3 || c.ac > 3 {
                return Err(Error::Invalid);
            }
        }
        // A sequential scan covers all 64 coefficients at full precision.
        if b[1 + 2 * n..] != [0, 63, 0] {
            return Err(Error::Invalid);
        }
        // Tables a webcam left out: 0 is the standard luminance table, 1 the chrominance one.
        let defaults = [(&DC_LUMA, &AC_LUMA), (&DC_CHROMA, &AC_CHROMA)];
        for c in &self.comp[..n] {
            if !self.quant_set[c.quant] {
                return Err(Error::Invalid);
            }
            for (slot, id, pick) in [(&mut self.dc, c.dc, 0), (&mut self.ac, c.ac, 1)] {
                if slot[id].is_none() {
                    let pair = defaults.get(id).ok_or(Error::Invalid)?;
                    slot[id] = Huffman::standard(if pick == 0 { pair.0 } else { pair.1 });
                }
            }
        }
        Ok(())
    }

    fn max_sampling(&self) -> (usize, usize) {
        let c = &self.comp[..self.ncomp];
        (c.iter().map(|c| c.h).max().unwrap_or(1), c.iter().map(|c| c.v).max().unwrap_or(1))
    }

    /// Decode the compressed data into one plane of samples per component. Plane `c` is
    /// `mcus_x * 8 * comp[c].h` samples wide (see `plane_width`), covering whole MCUs.
    fn decode_scan(&self, data: &[u8]) -> Result<[Vec<u8>; 3], Error> {
        let (hmax, vmax) = self.max_sampling();
        let mcus_x = self.width.div_ceil(8 * hmax);
        let mcus_y = self.height.div_ceil(8 * vmax);
        let mut planes: [Vec<u8>; 3] = [Vec::new(), Vec::new(), Vec::new()];
        for (c, plane) in self.comp[..self.ncomp].iter().zip(planes.iter_mut()) {
            let size = (mcus_x * 8 * c.h) * (mcus_y * 8 * c.v);
            plane.try_reserve_exact(size).map_err(|_| Error::TooLarge)?;
            plane.resize(size, 0);
        }
        let mut bits = Bits { data, pos: self.scan, acc: 0, n: 0, real: 0, ended: false };
        let mut pred = [0i32; 3];
        let mut left = self.restart;
        let mut coef = [0i32; 64];
        let mut px = [0u8; 64];
        for my in 0..mcus_y {
            for mx in 0..mcus_x {
                if self.restart != 0 {
                    if left == 0 {
                        bits.restart()?;
                        pred = [0; 3];
                        left = self.restart;
                    }
                    left -= 1;
                }
                for (ci, c) in self.comp[..self.ncomp].iter().enumerate() {
                    let (dc, ac) = match (&self.dc[c.dc], &self.ac[c.ac]) {
                        (Some(dc), Some(ac)) => (dc, ac),
                        _ => return Err(Error::Invalid),
                    };
                    let stride = mcus_x * 8 * c.h;
                    for by in 0..c.v {
                        for bx in 0..c.h {
                            let flat = bits.block(&mut coef, &self.quant[c.quant], &mut pred[ci], dc, ac)?;
                            idct(&coef, flat, &mut px);
                            let (x, y) = ((mx * c.h + bx) * 8, (my * c.v + by) * 8);
                            for (row, src) in px.chunks_exact(8).enumerate() {
                                let at = (y + row) * stride + x;
                                planes[ci][at..at + 8].copy_from_slice(src);
                            }
                        }
                    }
                }
            }
        }
        Ok(planes)
    }

    fn to_xrgb(&self, planes: &[Vec<u8>; 3]) -> Result<Image, Error> {
        let (w, h) = (self.width, self.height);
        let (hmax, vmax) = self.max_sampling();
        let mcus_x = w.div_ceil(8 * hmax);
        let mut px: Vec<u32> = Vec::new();
        px.try_reserve_exact(w * h).map_err(|_| Error::TooLarge)?;
        // Per component: its row length, and how far to shift a picture coordinate to reach its sample.
        let geometry = |c: &Component| (mcus_x * 8 * c.h, (hmax / c.h).trailing_zeros(), (vmax / c.v).trailing_zeros());
        let (ys, yh, yv) = geometry(&self.comp[0]);
        if self.ncomp == 1 {
            for y in 0..h {
                px.extend(planes[0][y * ys..y * ys + w].iter().map(|&v| u32::from(v) * 0x0001_0101));
            }
        } else {
            let (bs, bh, bv) = geometry(&self.comp[1]);
            let (rs, rh, rv) = geometry(&self.comp[2]);
            for y in 0..h {
                let luma = &planes[0][(y >> yv) * ys..];
                let cb = &planes[1][(y >> bv) * bs..];
                let cr = &planes[2][(y >> rv) * rs..];
                if yh == 0 {
                    for (x, &l) in luma[..w].iter().enumerate() {
                        px.push(ycbcr(l, cb[x >> bh], cr[x >> rh]));
                    }
                } else {
                    px.extend((0..w).map(|x| ycbcr(luma[x >> yh], cb[x >> bh], cr[x >> rh])));
                }
            }
        }
        Ok(Image { px, width: w, height: h })
    }
}

/// One JFIF YCbCr sample (BT.601, full range) as an XRGB8888 pixel.
fn ycbcr(y: u8, cb: u8, cr: u8) -> u32 {
    let (y, cb, cr) = ((i32::from(y) << 16) + 32768, i32::from(cb) - 128, i32::from(cr) - 128);
    let r = ((y + 91881 * cr) >> 16).clamp(0, 255) as u32;
    let g = ((y - 22554 * cb - 46802 * cr) >> 16).clamp(0, 255) as u32;
    let b = ((y + 116130 * cb) >> 16).clamp(0, 255) as u32;
    (r << 16) | (g << 8) | b
}

/// The compressed data as a stream of bits. A zero byte after 0xFF is stuffing and is dropped; any other
/// marker ends the stream, after which zero bits are supplied and counted as not real.
struct Bits<'a> {
    data: &'a [u8],
    pos: usize,
    /// The next bits, left-aligned: bit 63 is the next one. `n` of them are valid.
    acc: u64,
    n: u32,
    /// How many of the bits in `acc` came from the data. Negative: the decoder has used bits that do not
    /// exist, so the data ended early.
    real: i32,
    ended: bool,
}

impl Bits<'_> {
    /// Top `acc` up to at least 57 bits.
    fn fill(&mut self) {
        while self.n <= 56 {
            let mut byte = 0;
            if !self.ended {
                match (self.data.get(self.pos), self.data.get(self.pos + 1)) {
                    (Some(0xFF), Some(0x00)) => {
                        byte = 0xFF;
                        self.pos += 2;
                    }
                    (Some(0xFF), Some(0xFF)) => {
                        self.pos += 1; // a fill byte before a marker
                        continue;
                    }
                    (Some(0xFF), _) | (None, _) => self.ended = true,
                    (Some(&b), _) => {
                        byte = b;
                        self.pos += 1;
                    }
                }
            }
            if !self.ended {
                self.real += 8;
            }
            self.acc |= u64::from(byte) << (56 - self.n);
            self.n += 8;
        }
    }

    fn skip(&mut self, len: u32) {
        self.acc <<= len;
        self.n -= len;
        self.real -= len as i32;
    }

    /// The next `len` bits (0 to 16) as a number. `fill` must have run since the last 41 bits were taken.
    fn take(&mut self, len: u32) -> i32 {
        if len == 0 {
            return 0;
        }
        let v = (self.acc >> (64 - len)) as i32;
        self.skip(len);
        v
    }

    fn symbol(&mut self, t: &Huffman) -> Result<u8, Error> {
        self.fill();
        let entry = t.look[(self.acc >> (64 - LOOK)) as usize];
        if entry != 0 {
            self.skip(u32::from(entry >> 8));
            return Ok(entry as u8);
        }
        for len in LOOK as usize + 1..=16 {
            let code = (self.acc >> (64 - len)) as i32;
            if code <= t.max_code[len] && code >= t.min_code[len] {
                let index = t.first[len] + (code - t.min_code[len]) as usize;
                self.skip(len as u32);
                return t.symbols[..t.count].get(index).copied().ok_or(Error::Invalid);
            }
        }
        Err(Error::Invalid)
    }

    /// A value of `size` bits in the format's sign convention: the top bit clear means negative.
    fn value(&mut self, size: u32) -> i32 {
        let v = self.take(size);
        if size != 0 && v < 1 << (size - 1) {
            v - (1 << size) + 1
        } else {
            v
        }
    }

    /// Decode one block into `coef` (row-major, multiplied by the quantization table). Returns true when
    /// only the DC coefficient is not zero.
    fn block(&mut self, coef: &mut [i32; 64], q: &[u16; 64], pred: &mut i32, dc: &Huffman, ac: &Huffman) -> Result<bool, Error> {
        *coef = [0; 64];
        let size = u32::from(self.symbol(dc)?);
        if size > 11 {
            return Err(Error::Invalid);
        }
        // Real data keeps every coefficient within about +-1100; the clamps only stop damaged data from
        // overflowing the arithmetic further on.
        *pred = (*pred + self.value(size)).clamp(-2048, 2047);
        coef[0] = (*pred * i32::from(q[0])).clamp(-2047, 2047);
        let mut flat = true;
        let mut k = 1;
        while k < 64 {
            let rs = self.symbol(ac)?;
            let (run, size) = (usize::from(rs >> 4), u32::from(rs & 15));
            if size == 0 {
                if run != 15 {
                    break; // end of block
                }
                k += 16;
                continue;
            }
            k += run;
            if k > 63 {
                return Err(Error::Invalid);
            }
            let v = self.value(size);
            coef[usize::from(ZIGZAG[k])] = (v * i32::from(q[k])).clamp(-2047, 2047);
            flat = false;
            k += 1;
        }
        if self.real < 0 {
            return Err(Error::Invalid); // the data ended inside this block
        }
        Ok(flat)
    }

    /// At a restart interval: drop the padding bits and step over the restart marker that must follow.
    fn restart(&mut self) -> Result<(), Error> {
        self.fill(); // runs up to the marker, in case padding bytes are still unread
        match self.data.get(self.pos..self.pos + 2) {
            Some([0xFF, 0xD0..=0xD7]) if self.ended => self.pos += 2,
            _ => return Err(Error::Invalid),
        }
        (self.acc, self.n, self.real, self.ended) = (0, 0, 0, false);
        Ok(())
    }
}

/// One-dimensional inverse DCT of eight values (Loeffler, Ligtenberg and Moschytz; 13-bit constants, the
/// same as the encoder's forward transform). The result is scaled up by 2^13.
fn idct_1d(v: [i64; 8]) -> [i64; 8] {
    let z1 = (v[2] + v[6]) * 4433;
    let (t2, t3) = (z1 - v[6] * 15137, z1 + v[2] * 6270);
    let (t0, t1) = ((v[0] + v[4]) << 13, (v[0] - v[4]) << 13);
    let (t10, t13, t11, t12) = (t0 + t3, t0 - t3, t1 + t2, t1 - t2);
    let (o0, o1, o2, o3) = (v[7], v[5], v[3], v[1]);
    let (z1, z2, z3, z4) = (o0 + o3, o1 + o2, o0 + o2, o1 + o3);
    let z5 = (z3 + z4) * 9633;
    let (o0, o1, o2, o3) = (o0 * 2446, o1 * 16819, o2 * 25172, o3 * 12299);
    let (z1, z2) = (z1 * -7373, z2 * -20995);
    let (z3, z4) = (z3 * -16069 + z5, z4 * -3196 + z5);
    let (o0, o1, o2, o3) = (o0 + z1 + z3, o1 + z2 + z4, o2 + z2 + z3, o3 + z1 + z4);
    [t10 + o3, t11 + o2, t12 + o1, t13 + o0, t13 - o0, t12 - o1, t11 - o2, t10 - o3]
}

/// Inverse 8 x 8 DCT: coefficients (row-major, each within +-2047) to samples 0..255. `flat` says that only
/// `coef[0]` is set, the common case in smooth areas, which needs no transform at all.
fn idct(coef: &[i32; 64], flat: bool, out: &mut [u8; 64]) {
    if flat {
        out.fill((((coef[0] + 4) >> 3) + 128).clamp(0, 255) as u8);
        return;
    }
    // Columns first, kept 4 times too large for precision; a column without AC is its DC value.
    let mut ws = [0i64; 64];
    for c in 0..8 {
        let col: [i64; 8] = core::array::from_fn(|r| i64::from(coef[r * 8 + c]));
        if col[1..] == [0; 7] {
            for r in 0..8 {
                ws[r * 8 + c] = col[0] << 2;
            }
        } else {
            for (r, v) in idct_1d(col).into_iter().enumerate() {
                ws[r * 8 + c] = (v + (1 << 10)) >> 11;
            }
        }
    }
    for (row, o) in ws.chunks_exact(8).zip(out.chunks_exact_mut(8)) {
        let v = idct_1d([row[0], row[1], row[2], row[3], row[4], row[5], row[6], row[7]]);
        for (d, s) in o.iter_mut().zip(v) {
            *d = (((s + (1 << 17)) >> 18) + 128).clamp(0, 255) as u8;
        }
    }
}

#[cfg(test)]
mod tests;
