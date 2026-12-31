//! The decompressor that the tests and the example hand to the PNG decoder.

use c3pixel::png_dec::{Packed, Unzip};

struct Whole {
    data: Vec<u8>,
    at: usize,
}

impl Unzip for Whole {
    fn read(&mut self, out: &mut [u8]) -> Option<usize> {
        let n = out.len().min(self.data.len() - self.at);
        out[..n].copy_from_slice(&self.data[self.at..self.at + n]);
        self.at += n;
        Some(n)
    }
}

/// Decompresses everything at once, which is good enough here. What came before damage is kept, as a
/// streaming decompressor would have handed it out.
pub fn unzip<'a>(mut packed: Packed<'a>) -> Box<dyn Unzip + 'a> {
    let mut data = Vec::new();
    let mut buf = [0; 4096];
    loop {
        match packed.read(&mut buf) {
            0 => break,
            n => data.extend_from_slice(&buf[..n]),
        }
    }
    let data = miniz_oxide::inflate::decompress_to_vec_zlib_with_limit(&data, 1 << 28).unwrap_or_else(|e| e.output);
    Box::new(Whole { data, at: 0 })
}
