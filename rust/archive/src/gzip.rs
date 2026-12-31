//! gzip (RFC 1952): one compressed stream with a checksum.

use crate::crc::Crc;
use crate::deflate::{Deflater, Inflater};
use crate::io::{le16, le32, Error, Input, Result, Sink, Source};
use alloc::boxed::Box;

pub(crate) const MAGIC: [u8; 2] = [0x1F, 0x8B];

/// Unpacks a gzip file. Several members in a row are one stream; anything else after a member is ignored, as
/// gzip does.
pub struct GzipReader<'a> {
    pub(crate) input: Input<'a>,
    inflater: Inflater,
    crc: Crc,
    len: u32,
    state: State,
}

#[derive(PartialEq)]
enum State {
    First,
    Member,
    Between,
    End,
}

impl<'a> GzipReader<'a> {
    /// `src` may be a stream: it is read in order, and needs no size.
    pub fn new(src: Box<dyn Source + 'a>) -> Self {
        Self::from_input(Input::new(src))
    }

    pub(crate) fn from_input(input: Input<'a>) -> Self {
        GzipReader { input, inflater: Inflater::new(), crc: Crc::new(), len: 0, state: State::First }
    }

    /// 0 at the end, after the checksum was verified.
    pub fn read(&mut self, out: &mut [u8]) -> Result<usize> {
        loop {
            match self.state {
                State::End => return Ok(0),
                State::First => self.header()?,
                State::Between if self.input.peek(2)?.starts_with(&MAGIC) => self.header()?,
                State::Between => {
                    self.state = State::End;
                    continue;
                }
                State::Member => {}
            }
            self.state = State::Member;
            let mut unlimited = u64::MAX;
            let n = self.inflater.read(&mut self.input, &mut unlimited, out)?;
            if n > 0 || out.is_empty() {
                self.crc.update(&out[..n]);
                self.len = self.len.wrapping_add(n as u32);
                return Ok(n);
            }
            let mut trailer = [0; 8];
            self.input.read_exact(&mut trailer)?;
            if le32(&trailer, 0) != self.crc.value() || le32(&trailer, 4) != self.len {
                return Err(Error::Damaged("gzip checksum"));
            }
            self.state = State::Between;
        }
    }

    fn header(&mut self) -> Result<()> {
        let mut h = [0; 10];
        self.input.read_exact(&mut h)?;
        if h[..2] != MAGIC {
            return Err(Error::NotArchive);
        }
        if h[2] != 8 || h[3] & 0xE0 != 0 {
            return Err(Error::Unsupported("gzip variant"));
        }
        let flags = h[3];
        if flags & 4 != 0 {
            let mut n = [0; 2];
            self.input.read_exact(&mut n)?;
            for _ in 0..le16(&n, 0) {
                self.input.read_exact(&mut [0])?;
            }
        }
        // file name and comment, each ending with a zero byte; the name is not used, like gunzip
        for _ in 0..(flags >> 3 & 1) + (flags >> 4 & 1) {
            let mut b = [1];
            while b[0] != 0 {
                self.input.read_exact(&mut b)?;
            }
        }
        if flags & 2 != 0 {
            self.input.read_exact(&mut [0; 2])?;
        }
        self.inflater.reset();
        self.crc = Crc::new();
        self.len = 0;
        Ok(())
    }
}

/// Writes one gzip member.
pub struct GzipWriter {
    deflater: Deflater,
    crc: Crc,
    len: u32,
    started: bool,
    mtime: u32,
}

impl GzipWriter {
    /// `mtime` goes into the header: seconds since 1970, or 0 for none.
    pub fn new(mtime: u32) -> Self {
        GzipWriter { deflater: Deflater::new(), crc: Crc::new(), len: 0, started: false, mtime }
    }

    pub fn write(&mut self, data: &[u8], sink: &mut dyn Sink) -> Result<()> {
        self.start(sink)?;
        self.crc.update(data);
        self.len = self.len.wrapping_add(data.len() as u32);
        self.deflater.write(data, false, sink).map(|_| ())
    }

    pub fn finish(&mut self, sink: &mut dyn Sink) -> Result<()> {
        self.start(sink)?;
        self.deflater.write(&[], true, sink)?;
        sink.write_all(&self.crc.value().to_le_bytes())?;
        sink.write_all(&self.len.to_le_bytes())
    }

    fn start(&mut self, sink: &mut dyn Sink) -> Result<()> {
        if !self.started {
            self.started = true;
            let t = self.mtime.to_le_bytes();
            sink.write_all(&[MAGIC[0], MAGIC[1], 8, 0, t[0], t[1], t[2], t[3], 0, 3])?;
        }
        Ok(())
    }
}
