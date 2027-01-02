//! What every helper program of `thumbs` needs in MeoOS: [`Stdio`], its standard input and output as the two pipes, and
//! [`unzip`], the decompressor for pictures that are PNG files. A helper is then one line:
//!
//! ```ignore
//! serve_media(&mut Stdio::open(), |file, side| answer(file, side, thumbs_helper::unzip));
//! ```
//!
//! The program that wants the previews starts it with `Command::no_permissions` (docs/apps/images.md, "Previews").
#![no_std]
#![forbid(unsafe_code)]

extern crate alloc;

use alloc::boxed::Box;
use c3pixel::png_dec::{Packed, Unzip};
use meokit::process::{stdio, PipeReader, PipeWriter};
use thumbs::server::Pipes;

pub struct Stdio {
    input: PipeReader,
    output: PipeWriter,
}

impl Stdio {
    /// Take the standard input and output. Nothing else in the program may use them afterwards.
    pub fn open() -> Stdio {
        let (input, output) = stdio();
        Stdio { input, output }
    }
}

impl Pipes for Stdio {
    fn read(&mut self, buf: &mut [u8]) -> usize {
        self.input.read(buf).unwrap_or(0)
    }

    fn write(&mut self, data: &[u8]) -> bool {
        self.output.write_all(data).is_ok()
    }
}

/// The compressed data of a PNG file as a stream of the `archive` crate.
struct Stream<'a>(Packed<'a>);

impl archive::Source for Stream<'_> {
    fn read_at(&mut self, _pos: u64, buf: &mut [u8]) -> archive::Result<usize> {
        Ok(self.0.read(buf))
    }

    fn size(&self) -> Option<u64> {
        None
    }
}

struct Zlib<'a>(archive::ZlibReader<'a>);

impl Unzip for Zlib<'_> {
    fn read(&mut self, out: &mut [u8]) -> Option<usize> {
        self.0.read(out).ok()
    }
}

/// The `NewUnzip` of `thumbs::server`.
pub fn unzip<'a>(packed: Packed<'a>) -> Box<dyn Unzip + 'a> {
    Box::new(Zlib(archive::ZlibReader::new(Box::new(Stream(packed)))))
}
