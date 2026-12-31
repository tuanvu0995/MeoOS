//! One way to read a file, turned into what the two readers want.
use audiodec::Error;

/// A file that can be read at any place. An app implements it over its file API.
pub trait Source: Send + Sync {
    /// Size in bytes.
    fn size(&self) -> u64;
    /// Reads at `pos`; 0 means the end.
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error>;
}

/// Is it an MP4 (`ftyp` box first) or a Matroska file (EBML header)?
pub(crate) fn is_container(source: &mut impl Source) -> Result<bool, Error> {
    let mut head = [0u8; 8];
    let mut got = 0;
    while got < head.len() {
        match source.read_at(got as u64, &mut head[got..])? {
            0 => return Ok(false),
            n => got += n,
        }
    }
    Ok(head[4..] == *b"ftyp" || head.starts_with(b"\x1a\x45\xdf\xa3"))
}

/// Fails after a number of bytes, so that no file can make a caller read without end.
pub(crate) struct Limited<S> {
    source: S,
    left: u64,
}

impl<S> Limited<S> {
    pub fn new(source: S, left: u64) -> Limited<S> {
        Limited { source, left }
    }
}

impl<S: Source> Source for Limited<S> {
    fn size(&self) -> u64 {
        self.source.size()
    }
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error> {
        if self.left == 0 {
            return Err(Error::Damaged);
        }
        let max = buf.len().min(usize::try_from(self.left).unwrap_or(usize::MAX));
        let n = self.source.read_at(pos, &mut buf[..max])?;
        self.left = self.left.saturating_sub(n as u64);
        Ok(n)
    }
}

/// With a position, for `audiodec`.
pub(crate) struct Sequential<S> {
    source: S,
    pos: u64,
}

impl<S> Sequential<S> {
    pub fn new(source: S) -> Sequential<S> {
        Sequential { source, pos: 0 }
    }
}

impl<S: Source> audiodec::Source for Sequential<S> {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, Error> {
        let n = self.source.read_at(self.pos, buf)?;
        self.pos += n as u64;
        Ok(n)
    }
    fn seek(&mut self, pos: u64) -> Result<(), Error> {
        self.pos = pos;
        Ok(())
    }
    fn len(&self) -> u64 {
        self.source.size()
    }
}

/// For `c3container`.
pub(crate) struct Random<S>(pub S);

impl<S: Source> c3container::Source for Random<S> {
    fn len(&mut self) -> u64 {
        self.0.size()
    }
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, c3container::Error> {
        self.0.read_at(pos, buf).map_err(|e| match e {
            Error::Io => c3container::Error::Io(0),
            _ => c3container::Error::TooLarge,
        })
    }
}

pub(crate) fn from_container(e: c3container::Error) -> Error {
    use c3container::Error as E;
    match e {
        E::Io(_) => Error::Io,
        E::Unsupported => Error::Unsupported,
        E::Truncated | E::Malformed | E::TooLarge => Error::Damaged,
    }
}
