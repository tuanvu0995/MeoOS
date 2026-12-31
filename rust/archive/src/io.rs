//! Bytes in, bytes out, and the errors of the library.

use alloc::boxed::Box;
use alloc::vec;
use alloc::vec::Vec;

/// The most data one step handles, in bytes.
pub const CHUNK: usize = 32 * 1024;

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Error {
    /// The caller's file system or stream failed; the code is the caller's (MeoOS: a negative errno).
    Io(i32),
    /// The file or directory exists already.
    Exists,
    /// Not an archive this library knows.
    NotArchive,
    /// The archive ends too early or contradicts itself; the text says where, for a log.
    Damaged(&'static str),
    /// A valid archive that uses a feature this library does not have.
    Unsupported(&'static str),
    /// The entry needs a password.
    Encrypted,
    /// The contents would not fit in the space the caller allowed.
    NoSpace,
    /// A file became shorter while it was being compressed.
    Changed,
    /// A limit of this library was reached (number of entries, depth of folders).
    TooMany(&'static str),
}

pub type Result<T> = core::result::Result<T, Error>;

/// Where archive bytes come from: a file, or a stream that can only be read once.
pub trait Source {
    /// Reads up to `buf.len()` bytes at `pos`; 0 at the end. A stream is only ever asked for the next byte it has
    /// not delivered yet.
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize>;
    /// The size of a file. `None` marks a stream; zip files cannot be read from one.
    fn size(&self) -> Option<u64>;
}

/// Where archive bytes go.
pub trait Sink {
    /// Appends all of `data`.
    fn write_all(&mut self, data: &[u8]) -> Result<()>;
    /// Overwrites bytes written earlier; the end stays where it is. Only zip needs this.
    fn patch(&mut self, _pos: u64, _data: &[u8]) -> Result<()> {
        Err(Error::Unsupported("zip to a stream"))
    }
}

impl Source for &[u8] {
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize> {
        let start = pos.min(self.len() as u64) as usize;
        let n = buf.len().min(self.len() - start);
        buf[..n].copy_from_slice(&self[start..start + n]);
        Ok(n)
    }
    fn size(&self) -> Option<u64> {
        Some(self.len() as u64)
    }
}

impl Sink for Vec<u8> {
    fn write_all(&mut self, data: &[u8]) -> Result<()> {
        self.extend_from_slice(data);
        Ok(())
    }
    fn patch(&mut self, pos: u64, data: &[u8]) -> Result<()> {
        let start = pos as usize;
        self[start..start + data.len()].copy_from_slice(data);
        Ok(())
    }
}

/// A buffered position in a `Source`. The source is passed to every call, so two windows can share one.
pub(crate) struct Window {
    buf: Vec<u8>,
    start: usize,
    end: usize,
    /// Position in the source of `buf[end]`.
    next: u64,
}

impl Window {
    pub fn new() -> Self {
        Window { buf: vec![0; CHUNK], start: 0, end: 0, next: 0 }
    }

    pub fn pos(&self) -> u64 {
        self.next - (self.end - self.start) as u64
    }

    /// The unread bytes in the buffer, filled up to at least `want` (at most `CHUNK`) unless the source ends.
    pub fn peek(&mut self, src: &mut dyn Source, want: usize) -> Result<&[u8]> {
        if self.end - self.start < want {
            self.buf.copy_within(self.start..self.end, 0);
            self.end -= self.start;
            self.start = 0;
            while self.end < want {
                let n = src.read_at(self.next, &mut self.buf[self.end..])?;
                if n == 0 {
                    break;
                }
                self.end += n;
                self.next += n as u64;
            }
        }
        Ok(&self.buf[self.start..self.end])
    }

    /// Drops `n` bytes that `peek` returned.
    pub fn consume(&mut self, n: usize) {
        self.start = (self.start + n).min(self.end);
    }

    pub fn read(&mut self, src: &mut dyn Source, out: &mut [u8]) -> Result<usize> {
        let have = self.peek(src, 1)?;
        let n = have.len().min(out.len());
        out[..n].copy_from_slice(&have[..n]);
        self.consume(n);
        Ok(n)
    }

    pub fn read_exact(&mut self, src: &mut dyn Source, out: &mut [u8]) -> Result<()> {
        let mut done = 0;
        while done < out.len() {
            match self.read(src, &mut out[done..])? {
                0 => return Err(Error::Damaged("the file ends too early")),
                n => done += n,
            }
        }
        Ok(())
    }

    /// Moves to `pos`. Only for a source with a size.
    pub fn seek(&mut self, src: &dyn Source, pos: u64) -> Result<()> {
        let here = self.pos();
        if pos >= here && pos - here <= (self.end - self.start) as u64 {
            self.start += (pos - here) as usize;
            return Ok(());
        }
        if src.size().is_none_or(|s| pos > s) {
            return Err(Error::Damaged("a position outside the file"));
        }
        self.start = 0;
        self.end = 0;
        self.next = pos;
        Ok(())
    }
}

/// A `Source` with a window of its own.
pub(crate) struct Input<'a> {
    pub src: Box<dyn Source + 'a>,
    win: Window,
}

impl<'a> Input<'a> {
    pub fn new(src: Box<dyn Source + 'a>) -> Self {
        Input { src, win: Window::new() }
    }
    pub fn size(&self) -> Option<u64> {
        self.src.size()
    }
    pub fn pos(&self) -> u64 {
        self.win.pos()
    }
    pub fn peek(&mut self, want: usize) -> Result<&[u8]> {
        self.win.peek(&mut *self.src, want)
    }
    pub fn consume(&mut self, n: usize) {
        self.win.consume(n)
    }
    pub fn read(&mut self, out: &mut [u8]) -> Result<usize> {
        self.win.read(&mut *self.src, out)
    }
    pub fn read_exact(&mut self, out: &mut [u8]) -> Result<()> {
        self.win.read_exact(&mut *self.src, out)
    }
    pub fn seek(&mut self, pos: u64) -> Result<()> {
        self.win.seek(&*self.src, pos)
    }
}

pub(crate) fn le16(b: &[u8], at: usize) -> u16 {
    u16::from_le_bytes([b[at], b[at + 1]])
}

pub(crate) fn le32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
}

pub(crate) fn le64(b: &[u8], at: usize) -> u64 {
    le32(b, at) as u64 | (le32(b, at + 4) as u64) << 32
}
