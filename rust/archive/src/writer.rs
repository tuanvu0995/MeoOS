//! One interface over the formats that can be written.

use crate::gzip::GzipWriter;
use crate::io::{Result, Sink};
use crate::zip::ZipWriter;
use crate::{tar, Entry, Kind};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Format {
    Zip,
    Tar,
    TarGz,
}

/// Writes an archive: `begin`, `data` as often as needed, `end` for each entry, then `finish`.
/// Every call gets the same sink.
pub struct Writer {
    inner: Inner,
}

enum Inner {
    Zip(ZipWriter),
    Tar { gzip: Option<GzipWriter>, written: u64, size: u64 },
}

/// tar's bytes on their way to the file, counted, and compressed when `gzip` is there.
struct TarSink<'a> {
    gzip: &'a mut Option<GzipWriter>,
    written: &'a mut u64,
    out: &'a mut dyn Sink,
}

impl Sink for TarSink<'_> {
    fn write_all(&mut self, data: &[u8]) -> Result<()> {
        *self.written += data.len() as u64;
        match self.gzip {
            Some(g) => g.write(data, self.out),
            None => self.out.write_all(data),
        }
    }
}

impl Writer {
    pub fn new(format: Format) -> Self {
        let inner = match format {
            Format::Zip => Inner::Zip(ZipWriter::new()),
            Format::Tar => Inner::Tar { gzip: None, written: 0, size: 0 },
            Format::TarGz => Inner::Tar { gzip: Some(GzipWriter::new(0)), written: 0, size: 0 },
        };
        Writer { inner }
    }

    /// Starts a file or directory. A file needs `size`; for tar exactly that many bytes of data must follow.
    pub fn begin(&mut self, entry: &Entry, sink: &mut dyn Sink) -> Result<()> {
        let mut entry = entry.clone();
        if entry.kind == Kind::Dir {
            entry.size = None;
            if !entry.name.ends_with('/') {
                entry.name.push('/');
            }
        }
        match &mut self.inner {
            Inner::Zip(z) => z.begin(&entry, sink),
            Inner::Tar { gzip, written, size } => {
                *size = entry.size.unwrap_or(0);
                TarSink { gzip, written, out: sink }.write_all(&tar::header(&entry))
            }
        }
    }

    pub fn data(&mut self, data: &[u8], sink: &mut dyn Sink) -> Result<()> {
        match &mut self.inner {
            Inner::Zip(z) => z.data(data, sink),
            Inner::Tar { gzip, written, .. } => TarSink { gzip, written, out: sink }.write_all(data),
        }
    }

    pub fn end(&mut self, sink: &mut dyn Sink) -> Result<()> {
        match &mut self.inner {
            Inner::Zip(z) => z.end(sink),
            Inner::Tar { gzip, written, size } => tar::write_padding(*size, &mut TarSink { gzip, written, out: sink }),
        }
    }

    pub fn finish(&mut self, sink: &mut dyn Sink) -> Result<()> {
        match &mut self.inner {
            Inner::Zip(z) => z.finish(sink),
            Inner::Tar { gzip, written, .. } => {
                // two zero blocks, then up to a multiple of 20 blocks, which old programs expect
                let mut left = 2 * tar::BLOCK as u64;
                left += (*written + left).wrapping_neg() % (20 * tar::BLOCK as u64);
                while left > 0 {
                    TarSink { gzip, written, out: sink }.write_all(&[0; tar::BLOCK])?;
                    left -= tar::BLOCK as u64;
                }
                gzip.as_mut().map_or(Ok(()), |g| g.finish(sink))
            }
        }
    }
}
