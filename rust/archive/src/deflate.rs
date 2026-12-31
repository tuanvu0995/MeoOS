//! Streaming DEFLATE over miniz_oxide.

use crate::io::{Error, Input, Result, Sink, CHUNK};
use alloc::boxed::Box;
use alloc::vec;
use alloc::vec::Vec;
use miniz_oxide::deflate::core::CompressorOxide;
use miniz_oxide::deflate::stream::deflate;
use miniz_oxide::inflate::core::inflate_flags::{TINFL_FLAG_HAS_MORE_INPUT, TINFL_FLAG_PARSE_ZLIB_HEADER};
use miniz_oxide::inflate::core::{decompress, DecompressorOxide};
use miniz_oxide::inflate::TINFLStatus;
use miniz_oxide::{DataFormat, MZError, MZFlush, MZStatus};

/// How far back compressed data can refer: the output passes through a ring of this size.
const RING: usize = 32 * 1024;

/// miniz_oxide's own streaming wrapper builds a 43 KB object on the stack; this one keeps the ring on the heap.
pub(crate) struct Inflater {
    state: Box<DecompressorOxide>,
    ring: Vec<u8>,
    /// Where new output goes, and how many bytes before it have not been read yet.
    at: usize,
    ready: usize,
    done: bool,
    /// Set when the data has a zlib header and checksum, which miniz_oxide then verifies.
    flags: u32,
}

impl Inflater {
    pub fn new() -> Self {
        Inflater { state: Box::default(), ring: vec![0; RING], at: 0, ready: 0, done: false, flags: 0 }
    }

    pub fn zlib() -> Self {
        Inflater { flags: TINFL_FLAG_PARSE_ZLIB_HEADER, ..Self::new() }
    }

    pub fn reset(&mut self) {
        self.state.init();
        (self.at, self.ready, self.done) = (0, 0, false);
    }

    /// Unpacks into `out`, reading at most `limit` more bytes from `input` (`limit` is counted down).
    /// Returns 0 at the end of the compressed data.
    pub fn read(&mut self, input: &mut Input, limit: &mut u64, out: &mut [u8]) -> Result<usize> {
        while self.ready == 0 && !self.done {
            self.at %= RING;
            let have = input.peek(1)?;
            let n = (have.len() as u64).min(*limit) as usize;
            let flags = self.flags | if n > 0 { TINFL_FLAG_HAS_MORE_INPUT } else { 0 };
            let (status, used, made) = decompress(&mut self.state, &have[..n], &mut self.ring, self.at, flags);
            input.consume(used);
            *limit -= used as u64;
            self.at += made;
            self.ready = made;
            match status {
                TINFLStatus::Done => self.done = true,
                TINFLStatus::HasMoreOutput => {}
                TINFLStatus::NeedsMoreInput if n > 0 => {}
                TINFLStatus::NeedsMoreInput | TINFLStatus::FailedCannotMakeProgress => {
                    return Err(Error::Damaged("compressed data ends too early"));
                }
                TINFLStatus::Adler32Mismatch => return Err(Error::Damaged("zlib checksum")),
                _ => return Err(Error::Damaged("compressed data")),
            }
        }
        let n = self.ready.min(out.len());
        let from = self.at - self.ready;
        out[..n].copy_from_slice(&self.ring[from..from + n]);
        self.ready -= n;
        Ok(n)
    }
}

pub(crate) struct Deflater {
    state: Box<CompressorOxide>,
    out: Vec<u8>,
}

impl Deflater {
    pub fn new() -> Self {
        // The state holds a 64 KB array. `Box::default` builds it in place when optimised for size, `Box::new` does
        // not; the test `small_stack` watches over this.
        let mut state: Box<CompressorOxide> = Box::default();
        state.set_format_and_level(DataFormat::Raw, 6);
        Deflater { state, out: vec![0; CHUNK] }
    }

    pub fn reset(&mut self) {
        self.state.reset();
    }

    /// Compresses `data` into `sink`; returns the bytes written. `last` ends the compressed data.
    pub fn write(&mut self, mut data: &[u8], last: bool, sink: &mut dyn Sink) -> Result<u64> {
        let mut written = 0;
        let flush = if last { MZFlush::Finish } else { MZFlush::None };
        loop {
            let r = deflate(&mut self.state, data, &mut self.out, flush);
            data = &data[r.bytes_consumed..];
            sink.write_all(&self.out[..r.bytes_written])?;
            written += r.bytes_written as u64;
            match r.status {
                Ok(MZStatus::StreamEnd) => return Ok(written),
                Ok(_) | Err(MZError::Buf) => {}
                Err(_) => return Err(Error::Damaged("compressor state")),
            }
            if !last && data.is_empty() && r.bytes_written < self.out.len() {
                return Ok(written);
            }
        }
    }
}
