//! zlib (RFC 1950): the wrapper around compressed data inside other formats, such as PNG. Not an archive; here so
//! that the system has one decompressor.

use crate::deflate::Inflater;
use crate::io::{Input, Result, Source};
use alloc::boxed::Box;

/// Unpacks one zlib stream. Bytes after it are ignored.
pub struct ZlibReader<'a> {
    input: Input<'a>,
    inflater: Inflater,
}

impl<'a> ZlibReader<'a> {
    /// `src` may be a stream: it is read in order, and needs no size.
    pub fn new(src: Box<dyn Source + 'a>) -> Self {
        ZlibReader { input: Input::new(src), inflater: Inflater::zlib() }
    }

    /// Fills the start of `out` and returns how many bytes; 0 at the end, after the Adler-32 was verified.
    /// The caller limits the total.
    pub fn read(&mut self, out: &mut [u8]) -> Result<usize> {
        self.inflater.read(&mut self.input, &mut { u64::MAX }, out)
    }
}
