//! Copies of decoded pictures. A decoder's own picture is gone with the next call, and a player needs a few ahead.

use alloc::vec::Vec;
use c3video::{Matrix, Picture, Plane, Samples};

/// There is no memory for a picture.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NoMemory;

/// One picture with its time in microseconds. The planes lie behind each other without gaps; the memory is used again
/// by the next picture that is stored here.
pub struct Frame {
    pub time: i64,
    width: usize,
    height: usize,
    /// U and V, as (width, height); `None` for black and white.
    chroma: Option<(usize, usize)>,
    half_width: bool,
    half_height: bool,
    matrix: Matrix,
    full_range: bool,
    /// Bits of a sample: 8 are in `bytes`, more in `words`.
    bits: u8,
    bytes: Vec<u8>,
    words: Vec<u16>,
}

/// Memory for the samples of a picture, in bytes.
pub fn size_of(p: &Picture) -> usize {
    let (cw, ch) = p.chroma_size();
    let samples = p.width * p.height + if p.chroma.is_some() { 2 * cw * ch } else { 0 };
    samples * if matches!(p.luma.samples, Samples::Wide(..)) { 2 } else { 1 }
}

impl Default for Frame {
    fn default() -> Frame {
        Frame {
            time: 0,
            width: 0,
            height: 0,
            chroma: None,
            half_width: false,
            half_height: false,
            matrix: Matrix::Bt709,
            full_range: false,
            bits: 8,
            bytes: Vec::new(),
            words: Vec::new(),
        }
    }
}

impl Frame {
    /// Take over a picture.
    pub fn store(&mut self, time: i64, p: &Picture) -> Result<(), NoMemory> {
        self.time = time;
        (self.width, self.height) = (p.width, p.height);
        self.chroma = p.chroma.as_ref().map(|_| p.chroma_size());
        (self.half_width, self.half_height) = (p.half_width, p.half_height);
        (self.matrix, self.full_range) = (p.matrix, p.full_range);
        self.bits = match p.luma.samples {
            Samples::Bits8(_) => 8,
            Samples::Wide(_, bits) => bits,
        };
        self.bytes.clear();
        self.words.clear();
        let samples = size_of(p) / if self.bits > 8 { 2 } else { 1 };
        if self.bits > 8 {
            self.words.try_reserve_exact(samples).map_err(|_| NoMemory)?;
        } else {
            self.bytes.try_reserve_exact(samples).map_err(|_| NoMemory)?;
        }
        self.add(&p.luma, p.width, p.height);
        let (cw, ch) = p.chroma_size();
        for c in p.chroma.iter().flatten() {
            self.add(c, cw, ch);
        }
        Ok(())
    }

    fn add(&mut self, plane: &Plane, width: usize, height: usize) {
        for y in 0..height {
            let row = y * plane.stride..y * plane.stride + width;
            match plane.samples {
                Samples::Bits8(s) => self.bytes.extend_from_slice(&s[row]),
                Samples::Wide(s, _) => self.words.extend_from_slice(&s[row]),
            }
        }
    }

    pub fn picture(&self) -> Picture<'_> {
        let plane = |from: usize, width: usize, height: usize| Plane {
            samples: if self.bits > 8 {
                Samples::Wide(&self.words[from..from + width * height], self.bits)
            } else {
                Samples::Bits8(&self.bytes[from..from + width * height])
            },
            stride: width,
        };
        let luma = self.width * self.height;
        Picture {
            width: self.width,
            height: self.height,
            luma: plane(0, self.width, self.height),
            chroma: self.chroma.map(|(w, h)| [plane(luma, w, h), plane(luma + w * h, w, h)]),
            half_width: self.half_width,
            half_height: self.half_height,
            matrix: self.matrix,
            full_range: self.full_range,
        }
    }
}
