//! One interface over the formats: detects the format, then lists and reads entries in order.

use crate::gzip::{GzipReader, MAGIC};
use crate::io::{Error, Input, Result, Source, CHUNK};
use crate::name::{archive_stem, has_extension};
use crate::tar::{is_header, Stream, TarReader, BLOCK};
use crate::zip::ZipReader;
use crate::{Entry, Kind};
use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

/// Reads an archive from front to back: `next_entry`, then `read` until 0 or not at all, then `next_entry` again.
pub struct Reader<'a> {
    inner: Inner<'a>,
    /// Room for data that is read only to get past it.
    scratch: Vec<u8>,
}

enum Inner<'a> {
    Zip(ZipReader<'a>),
    Tar(Box<TarReader<'a>>),
    /// A single compressed file. `head` is its start, read to see whether it is a tar.
    Gzip {
        reader: GzipReader<'a>,
        head: Vec<u8>,
        name: Option<String>,
    },
}

impl<'a> Reader<'a> {
    /// `file_name` is the name of the archive, without folders. The contents decide the format; the name is used
    /// for the file inside a plain .gz.
    pub fn open(src: Box<dyn Source + 'a>, file_name: &str) -> Result<Self> {
        let mut input = Input::new(src);
        // an empty tar is all zeros, and so are many files that are not: there the name decides
        let named_tar = [".tar", ".tar.gz", ".tgz"].iter().any(|e| has_extension(file_name, e));
        let starts_tar = |b: &[u8; BLOCK]| is_header(b) || (named_tar && b.iter().all(|&b| b == 0));
        let start = input.peek(BLOCK)?;
        let inner = if start.starts_with(&MAGIC) {
            let mut stream = Stream::Gzip(GzipReader::from_input(input));
            let mut head = [0; BLOCK];
            let n = stream.read_full(&mut head)?;
            match stream {
                Stream::Gzip(reader) if n < BLOCK || !starts_tar(&head) => {
                    let name = archive_stem(file_name).unwrap_or(file_name);
                    Inner::Gzip { reader, head: head[..n].to_vec(), name: Some(String::from(name)) }
                }
                stream => Inner::Tar(Box::new(TarReader::new(stream, head))),
            }
        } else if let Some(head) = start.first_chunk::<BLOCK>().copied().filter(|b| starts_tar(b)) {
            input.consume(BLOCK);
            Inner::Tar(Box::new(TarReader::new(Stream::Plain(input), head)))
        } else if start.starts_with(b"PK") || input.size().is_some() {
            // the end of a zip file identifies it: it may start with a program that unpacks it
            Inner::Zip(ZipReader::new(input)?)
        } else {
            return Err(Error::NotArchive);
        };
        Ok(Reader { inner, scratch: vec![0; CHUNK] })
    }

    /// The next entry, or `None` at the end. Goes past what is left of the current one.
    pub fn next_entry(&mut self) -> Result<Option<Entry>> {
        while !self.skip()? {}
        match &mut self.inner {
            Inner::Zip(z) => z.next(),
            Inner::Tar(t) => {
                let entry = t.next()?;
                if entry.is_none() {
                    // the gzip checksum comes after tar's zero padding; do not follow padding without end
                    for _ in 0..32 {
                        if !t.is_gzip() || t.read_rest(&mut self.scratch)? == 0 {
                            break;
                        }
                    }
                }
                Ok(entry)
            }
            Inner::Gzip { name, .. } => Ok(name.take().map(|name| Entry {
                name,
                kind: Kind::File,
                size: None,
                mtime: None,
                executable: false,
                encrypted: false,
            })),
        }
    }

    /// Data of the current entry; 0 at its end. Checksums are verified on the way: data already returned can still
    /// turn out to be damaged.
    pub fn read(&mut self, out: &mut [u8]) -> Result<usize> {
        match &mut self.inner {
            Inner::Zip(z) => z.read(out),
            Inner::Tar(t) => t.read(out),
            Inner::Gzip { reader, head, .. } if head.is_empty() => reader.read(out),
            Inner::Gzip { head, .. } => {
                let n = head.len().min(out.len());
                out[..n].copy_from_slice(&head[..n]);
                head.drain(..n);
                Ok(n)
            }
        }
    }

    /// Takes one step towards the end of the current entry; true when there. For a job that must not block:
    /// `next_entry` does the same in one go.
    pub fn skip(&mut self) -> Result<bool> {
        match &mut self.inner {
            Inner::Zip(z) => {
                z.leave();
                Ok(true)
            }
            Inner::Tar(t) => t.skip(&mut self.scratch),
            Inner::Gzip { name: Some(_), .. } => Ok(true),
            Inner::Gzip { .. } => Ok(self.read_scratch()? == 0),
        }
    }

    fn read_scratch(&mut self) -> Result<usize> {
        let mut scratch = core::mem::take(&mut self.scratch);
        let n = self.read(&mut scratch);
        self.scratch = scratch;
        n
    }

    /// How many bytes of the archive file are behind the reader, about.
    pub fn position(&self) -> u64 {
        match &self.inner {
            Inner::Zip(z) => z.done,
            Inner::Tar(t) => t.stream().input().pos(),
            Inner::Gzip { reader, .. } => reader.input.pos(),
        }
    }

    /// The size of the archive file, when it is a file.
    pub fn size(&self) -> Option<u64> {
        match &self.inner {
            Inner::Zip(z) => z.size(),
            Inner::Tar(t) => t.stream().input().size(),
            Inner::Gzip { reader, .. } => reader.input.size(),
        }
    }

    /// The number of entries, as the archive claims. Only zip says.
    pub fn entries(&self) -> Option<u64> {
        match &self.inner {
            Inner::Zip(z) => Some(z.entries),
            _ => None,
        }
    }
}
