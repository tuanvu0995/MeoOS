//! Reading the file: the `Source` trait an app implements over its file, and `Window`, a small read-ahead
//! buffer that keeps header parsing from turning into one system call per field.

use alloc::vec::Vec;
use core::fmt;

/// Why a file could not be read.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// The source failed; the value is the source's own code (a negative errno on MeoOS).
    Io(i32),
    /// The file ends before something it promises.
    Truncated,
    /// The file breaks the rules of its format.
    Malformed,
    /// Not a format, or not a variant of it, that this crate reads.
    Unsupported,
    /// A part of the file is larger than the limits of this crate.
    TooLarge,
}

impl core::error::Error for Error {}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        match self {
            Error::Io(code) => write!(f, "read error {code}"),
            Error::Truncated => f.write_str("the file is cut off"),
            Error::Malformed => f.write_str("the file is damaged"),
            Error::Unsupported => f.write_str("the format is not supported"),
            Error::TooLarge => f.write_str("a part of the file is too large"),
        }
    }
}

/// A file that can be read at any position.
#[allow(clippy::len_without_is_empty)] // no reader asks
pub trait Source {
    /// The length in bytes. Asked once, when the file is opened.
    fn len(&mut self) -> u64;
    /// Read up to `buf.len()` bytes at `pos` and return how many were read; 0 means the end of the file.
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error>;
}

/// A file held in memory.
impl Source for &[u8] {
    fn len(&mut self) -> u64 {
        <[u8]>::len(self) as u64
    }
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error> {
        let from = usize::try_from(pos).map_or(<[u8]>::len(self), |p| p.min(<[u8]>::len(self)));
        let n = buf.len().min(<[u8]>::len(self) - from);
        buf[..n].copy_from_slice(&self[from..from + n]);
        Ok(n)
    }
}

/// Size of the read-ahead buffer. Reads of at least this size go straight to the caller's memory.
const WINDOW: usize = 32 * 1024;

/// A `Source` with a read-ahead buffer.
pub(crate) struct Window<S> {
    source: S,
    len: u64,
    buf: Vec<u8>,
    start: u64,
}

impl<S: Source> Window<S> {
    pub fn new(mut source: S) -> Self {
        let len = source.len();
        Window { source, len, buf: Vec::new(), start: 0 }
    }

    pub fn len(&self) -> u64 {
        self.len
    }

    /// Fill `out` from `pos`, or fail with `Truncated`.
    pub fn read(&mut self, pos: u64, out: &mut [u8]) -> Result<(), Error> {
        let end = pos.checked_add(out.len() as u64).ok_or(Error::Truncated)?;
        if end > self.len {
            return Err(Error::Truncated);
        }
        if out.len() >= WINDOW {
            return match fill(&mut self.source, pos, out)? {
                n if n == out.len() => Ok(()),
                _ => Err(Error::Truncated),
            };
        }
        if pos < self.start || end > self.start + self.buf.len() as u64 {
            self.buf.resize(WINDOW, 0);
            let n = match fill(&mut self.source, pos, &mut self.buf) {
                Ok(n) => n,
                Err(e) => {
                    self.buf.clear();
                    return Err(e);
                }
            };
            self.buf.truncate(n);
            self.start = pos;
            if n < out.len() {
                return Err(Error::Truncated);
            }
        }
        let at = (pos - self.start) as usize;
        out.copy_from_slice(&self.buf[at..at + out.len()]);
        Ok(())
    }

    /// Replace the content of `out` with `size` bytes from `pos`. Nothing is reserved for a size above `limit`
    /// or beyond the end of the file.
    pub fn read_vec(&mut self, pos: u64, size: u64, limit: u64, out: &mut Vec<u8>) -> Result<(), Error> {
        out.clear();
        if pos.checked_add(size).is_none_or(|end| end > self.len) {
            return Err(Error::Truncated);
        }
        if size > limit {
            return Err(Error::TooLarge);
        }
        out.try_reserve(size as usize).map_err(|_| Error::TooLarge)?;
        out.resize(size as usize, 0);
        self.read(pos, out)
    }
}

/// Read until `out` is full or the file ends; returns the number of bytes read.
fn fill(source: &mut impl Source, pos: u64, out: &mut [u8]) -> Result<usize, Error> {
    let mut done = 0;
    while done < out.len() {
        match source.read_at(pos + done as u64, &mut out[done..])? {
            0 => break,
            n => done += n.min(out.len() - done),
        }
    }
    Ok(done)
}

/// Big-endian fields of a byte slice. `None` when the slice is too short.
pub(crate) fn be16(b: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_be_bytes(b.get(at..at.checked_add(2)?)?.try_into().ok()?))
}

pub(crate) fn be32(b: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_be_bytes(b.get(at..at.checked_add(4)?)?.try_into().ok()?))
}

pub(crate) fn be64(b: &[u8], at: usize) -> Option<u64> {
    Some(u64::from_be_bytes(b.get(at..at.checked_add(8)?)?.try_into().ok()?))
}
