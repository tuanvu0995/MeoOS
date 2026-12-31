//! tar: 512-byte headers followed by the data. Reads v7, ustar, GNU long names and pax; writes ustar, with a
//! pax header in front of an entry whose name or size does not fit.

use crate::gzip::GzipReader;
use crate::io::{Error, Input, Result, Sink};
use crate::name::{cut, decode};
use crate::{Entry, Kind};
use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

pub(crate) const BLOCK: usize = 512;
/// The longest pax header or GNU long name accepted, in bytes.
const MAX_META: u64 = 1 << 20;

/// The bytes of a tar file, plain or inside gzip.
pub(crate) enum Stream<'a> {
    Plain(Input<'a>),
    Gzip(GzipReader<'a>),
}

impl<'a> Stream<'a> {
    pub fn read(&mut self, out: &mut [u8]) -> Result<usize> {
        match self {
            Stream::Plain(i) => i.read(out),
            Stream::Gzip(g) => g.read(out),
        }
    }

    pub fn input(&self) -> &Input<'a> {
        match self {
            Stream::Plain(i) => i,
            Stream::Gzip(g) => &g.input,
        }
    }

    /// Reads until `out` is full or the stream ends.
    pub fn read_full(&mut self, out: &mut [u8]) -> Result<usize> {
        let mut done = 0;
        while done < out.len() {
            match self.read(&mut out[done..])? {
                0 => break,
                n => done += n,
            }
        }
        Ok(done)
    }
}

pub(crate) struct TarReader<'a> {
    stream: Stream<'a>,
    /// The first block, read while the format was being detected.
    first: Option<[u8; BLOCK]>,
    /// Bytes of the current entry not read yet, and the padding after them.
    left: u64,
    pad: u64,
}

/// What pax headers and GNU long-name entries say about the entry after them.
#[derive(Default)]
struct Extra {
    name: Option<String>,
    size: Option<u64>,
    mtime: Option<i64>,
    sparse: bool,
}

impl<'a> TarReader<'a> {
    pub fn new(stream: Stream<'a>, first: [u8; BLOCK]) -> Self {
        TarReader { stream, first: Some(first), left: 0, pad: 0 }
    }

    pub fn stream(&self) -> &Stream<'a> {
        &self.stream
    }

    pub fn is_gzip(&self) -> bool {
        matches!(self.stream, Stream::Gzip(_))
    }

    /// Bytes after the end of the archive.
    pub fn read_rest(&mut self, out: &mut [u8]) -> Result<usize> {
        self.stream.read(out)
    }

    /// The next entry; the current one must have been read or skipped to its end.
    pub fn next(&mut self) -> Result<Option<Entry>> {
        let mut extra = Extra::default();
        loop {
            let mut h = [0; BLOCK];
            match self.first.take() {
                Some(first) => h = first,
                None => match self.stream.read_full(&mut h)? {
                    0 => return Ok(None), // some writers leave out the two zero blocks at the end
                    BLOCK => {}
                    _ => return Err(Error::Damaged("tar header")),
                },
            }
            if h.iter().all(|&b| b == 0) {
                return Ok(None);
            }
            if !is_header(&h) {
                return Err(Error::Damaged("tar header checksum"));
            }
            let size = number(&h[124..136])?;
            match h[156] {
                b'x' => pax(&self.meta(size)?, &mut extra)?,
                b'L' => extra.name = Some(decode(until_zero(&self.meta(size)?))),
                // names of links, and pax defaults for the whole archive, change nothing that is used here
                b'K' | b'g' => drop(self.meta(size)?),
                _ => return self.entry(&h, size, extra).map(Some),
            }
        }
    }

    fn entry(&mut self, h: &[u8; BLOCK], size: u64, extra: Extra) -> Result<Entry> {
        let size = extra.size.unwrap_or(size);
        let name = extra.name.unwrap_or_else(|| {
            let name = decode(until_zero(&h[..100]));
            let prefix = if &h[257..263] == b"ustar\0" { until_zero(&h[345..500]) } else { &[] };
            if prefix.is_empty() {
                name
            } else {
                format!("{}/{}", decode(prefix), name)
            }
        });
        let kind = match h[156] {
            _ if extra.sparse => Kind::Other,
            b'0' | 0 | b'7' if name.ends_with('/') => Kind::Dir,
            b'0' | 0 | b'7' => Kind::File,
            b'5' => Kind::Dir,
            b'1' | b'2' => Kind::Link,
            _ => Kind::Other,
        };
        // links and directories have no data, whatever their size field says
        self.left = if matches!(h[156], b'1'..=b'6') { 0 } else { size };
        self.pad = padding(self.left);
        self.left.checked_add(self.pad).ok_or(Error::Damaged("tar entry size"))?;
        Ok(Entry {
            name,
            kind,
            size: Some(if kind == Kind::File { size } else { 0 }),
            mtime: extra.mtime.or(number(&h[136..148]).ok().and_then(|t| i64::try_from(t).ok())),
            executable: number(&h[100..108]).unwrap_or(0) & 0o111 != 0,
            encrypted: false,
        })
    }

    /// Data of the current entry; 0 at its end.
    pub fn read(&mut self, out: &mut [u8]) -> Result<usize> {
        let n = (out.len() as u64).min(self.left) as usize;
        if n == 0 {
            return Ok(0);
        }
        match self.stream.read(&mut out[..n])? {
            0 => Err(Error::Damaged("the file ends too early")),
            n => {
                self.left -= n as u64;
                Ok(n)
            }
        }
    }

    /// Goes towards the end of the entry, at most one buffer at a time; true when there.
    pub fn skip(&mut self, scratch: &mut [u8]) -> Result<bool> {
        let rest = self.left + self.pad;
        if rest == 0 {
            return Ok(true);
        }
        if let Stream::Plain(input) = &mut self.stream {
            if input.size().is_some() {
                let to = input.pos().checked_add(rest).ok_or(Error::Damaged("tar entry size"))?;
                input.seek(to)?;
                (self.left, self.pad) = (0, 0);
                return Ok(true);
            }
        }
        let n = (scratch.len() as u64).min(rest) as usize;
        let got = self.stream.read(&mut scratch[..n])? as u64;
        if got == 0 {
            return Err(Error::Damaged("the file ends too early"));
        }
        let data = got.min(self.left);
        self.left -= data;
        self.pad -= got - data;
        Ok(self.left + self.pad == 0)
    }

    /// The whole contents of a header entry, and its padding.
    fn meta(&mut self, size: u64) -> Result<Vec<u8>> {
        if size > MAX_META {
            return Err(Error::Damaged("tar long header"));
        }
        let mut data = vec![0; (size + padding(size)) as usize];
        if self.stream.read_full(&mut data)? != data.len() {
            return Err(Error::Damaged("tar long header"));
        }
        data.truncate(size as usize);
        Ok(data)
    }
}

fn padding(size: u64) -> u64 {
    size.wrapping_neg() % BLOCK as u64
}

fn until_zero(field: &[u8]) -> &[u8] {
    &field[..field.iter().position(|&b| b == 0).unwrap_or(field.len())]
}

/// True for a tar header: its checksum is right.
pub(crate) fn is_header(h: &[u8; BLOCK]) -> bool {
    h[0] != 0 && number(&h[148..156]).is_ok_and(|n| n == checksum(h))
}

fn checksum(h: &[u8; BLOCK]) -> u64 {
    h.iter().enumerate().map(|(i, &b)| if (148..156).contains(&i) { 32 } else { b as u64 }).sum()
}

/// A numeric field: octal digits, or a big-endian binary number when the top bit is set (GNU).
fn number(field: &[u8]) -> Result<u64> {
    const BAD: Error = Error::Damaged("tar number");
    if field[0] & 0x80 != 0 {
        let mut n = (field[0] & 0x7F) as u64;
        for &b in &field[1..] {
            n = n.checked_mul(256).ok_or(BAD)? | b as u64;
        }
        return Ok(n);
    }
    let mut n = 0u64;
    for &b in until_zero(field).trim_ascii() {
        if !(b'0'..=b'7').contains(&b) {
            return Err(BAD);
        }
        n = n * 8 + (b - b'0') as u64; // at most 12 digits
    }
    Ok(n)
}

/// Reads pax records: "<length> <key>=<value>\n".
fn pax(mut data: &[u8], extra: &mut Extra) -> Result<()> {
    const BAD: Error = Error::Damaged("pax header");
    while !data.is_empty() {
        let space = data.iter().position(|&b| b == b' ').ok_or(BAD)?;
        let text = |b: &[u8]| core::str::from_utf8(b).ok().map(String::from);
        let len: usize = text(&data[..space]).and_then(|s| s.parse().ok()).ok_or(BAD)?;
        if len <= space + 1 || len > data.len() || data[len - 1] != b'\n' {
            return Err(BAD);
        }
        let record = &data[space + 1..len - 1];
        let eq = record.iter().position(|&b| b == b'=').ok_or(BAD)?;
        let value = &record[eq + 1..];
        match &record[..eq] {
            b"path" => extra.name = Some(decode(value)),
            b"size" => extra.size = Some(text(value).and_then(|s| s.parse().ok()).ok_or(BAD)?),
            b"mtime" => extra.mtime = text(value).and_then(|s| s.split('.').next()?.parse().ok()),
            key if key.starts_with(b"GNU.sparse.") => extra.sparse = true,
            _ => {}
        }
        data = &data[len..];
    }
    Ok(())
}

/// The largest size and time that fit in 11 octal digits.
const MAX_OCTAL: u64 = 0o77777777777;

/// The header blocks of an entry. A directory's name must end with a slash.
pub(crate) fn header(e: &Entry) -> Vec<u8> {
    let size = e.size.unwrap_or(0);
    let mtime = e.mtime.unwrap_or(0).clamp(0, MAX_OCTAL as i64) as u64;
    let split = split_name(&e.name);
    let mut out = Vec::new();
    if split.is_none() || size > MAX_OCTAL {
        let mut records = record("path", &e.name);
        if size > MAX_OCTAL {
            records.push_str(&record("size", &format!("{size}")));
        }
        out.extend(block(("", "././@PaxHeader"), records.len() as u64, 0o644, mtime, b'x'));
        out.extend(records.as_bytes());
        out.resize(out.len() + padding(records.len() as u64) as usize, 0);
    }
    // the name in the plain header is only a fallback for programs that do not know pax
    let short = split.unwrap_or(("", cut(&e.name, 99)));
    let (mode, kind) = match e.kind {
        Kind::Dir => (0o755, b'5'),
        _ => (if e.executable { 0o755 } else { 0o644 }, b'0'),
    };
    out.extend(block(short, size.min(MAX_OCTAL), mode, mtime, kind));
    out
}

/// The end of an entry with `size` bytes of data.
pub(crate) fn write_padding(size: u64, sink: &mut dyn Sink) -> Result<()> {
    sink.write_all(&[0; BLOCK][..padding(size) as usize])
}

/// Splits a name into ustar's prefix (155 bytes) and name (100 bytes) fields.
fn split_name(name: &str) -> Option<(&str, &str)> {
    if name.len() <= 100 {
        return Some(("", name));
    }
    let cut = name.len() - 101 + name.as_bytes()[name.len() - 101..name.len() - 1].iter().position(|&b| b == b'/')?;
    (cut <= 155 && cut > 0).then(|| (&name[..cut], &name[cut + 1..]))
}

fn record(key: &str, value: &str) -> String {
    let rest = key.len() + value.len() + 3; // space, '=', newline
    let mut len = rest;
    while len != rest + format!("{len}").len() {
        len = rest + format!("{len}").len();
    }
    format!("{len} {key}={value}\n")
}

fn block((prefix, name): (&str, &str), size: u64, mode: u32, mtime: u64, kind: u8) -> [u8; BLOCK] {
    let mut h = [0; BLOCK];
    let mut put = |at: usize, s: &str| h[at..at + s.len()].copy_from_slice(s.as_bytes());
    put(0, name);
    put(100, &format!("{mode:07o}"));
    put(108, "0000000");
    put(116, "0000000");
    put(124, &format!("{size:011o}"));
    put(136, &format!("{mtime:011o}"));
    put(257, "ustar\x0000");
    put(345, prefix);
    h[156] = kind;
    let sum = format!("{:06o}\0 ", checksum(&h));
    h[148..156].copy_from_slice(sum.as_bytes());
    h
}
