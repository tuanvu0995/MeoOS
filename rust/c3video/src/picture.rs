//! A decoded picture: borrowed planes, and what their numbers mean.

/// The samples of a plane. Video of more than 8 bits uses two bytes per sample in the machine's own order.
#[derive(Clone, Copy, Debug)]
pub enum Samples<'a> {
    Bits8(&'a [u8]),
    /// The value is the number of bits in use, 9 to 14.
    Wide(&'a [u16], u8),
}

/// One plane: `stride` samples from one row to the next.
#[derive(Clone, Copy, Debug)]
pub struct Plane<'a> {
    pub samples: Samples<'a>,
    pub stride: usize,
}

/// How Y, U and V were made from red, green and blue.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Matrix {
    /// Standard definition.
    Bt601,
    /// High definition.
    Bt709,
    /// Ultra high definition, the non-constant luminance form.
    Bt2020,
}

impl Matrix {
    /// From the number that H.264, H.265, VP9 (as FFmpeg maps it) and AV1 streams carry (ITU-T H.273). Streams
    /// often leave it out, and then the size decides.
    pub fn from_code(code: u32, height: usize) -> Matrix {
        match code {
            1 => Matrix::Bt709,
            5 | 6 => Matrix::Bt601,
            9 | 10 => Matrix::Bt2020,
            _ if height > 576 => Matrix::Bt709,
            _ => Matrix::Bt601,
        }
    }
}

/// A decoded picture. `chroma` is `None` for black and white video.
#[derive(Clone, Copy, Debug)]
pub struct Picture<'a> {
    pub width: usize,
    pub height: usize,
    pub luma: Plane<'a>,
    /// U and V.
    pub chroma: Option<[Plane<'a>; 2]>,
    /// Whether U and V have half the width and half the height (4:2:0 is both, 4:2:2 the first, 4:4:4 neither).
    pub half_width: bool,
    pub half_height: bool,
    pub matrix: Matrix,
    /// Samples use the whole range of numbers instead of 16 to 235 (Y) and 16 to 240 (U and V).
    pub full_range: bool,
}

impl Picture<'_> {
    /// Size of the U and V planes.
    pub fn chroma_size(&self) -> (usize, usize) {
        let half = |n: usize, yes: bool| if yes { n.div_ceil(2) } else { n };
        (half(self.width, self.half_width), half(self.height, self.half_height))
    }

    /// Whether every plane holds as many samples as the size says.
    pub fn is_valid(&self) -> bool {
        let holds = |p: &Plane, w: usize, h: usize| {
            let (len, bits) = match p.samples {
                Samples::Bits8(s) => (s.len(), 8),
                Samples::Wide(s, bits) => (s.len(), bits),
            };
            let need = (h - 1).checked_mul(p.stride).and_then(|n| n.checked_add(w));
            p.stride >= w && (8..=14).contains(&bits) && need.is_some_and(|n| n <= len)
        };
        let (cw, ch) = self.chroma_size();
        self.width != 0
            && self.height != 0
            && holds(&self.luma, self.width, self.height)
            && self.chroma.iter().flatten().all(|p| holds(p, cw, ch))
    }
}
