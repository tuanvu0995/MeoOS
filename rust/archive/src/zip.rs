//! zip: entries one after another, and a directory of them at the end. Reads stored and deflated entries, zip64
//! included; the directory is read as it is walked, never held in memory. Writes deflated entries.

use crate::crc::Crc;
use crate::deflate::{Deflater, Inflater};
use crate::io::{le16, le32, le64, Error, Input, Result, Sink, Window};
use crate::name::decode;
use crate::time::{from_dos, to_dos};
use crate::{Entry, Kind};
use alloc::vec;
use alloc::vec::Vec;

const LOCAL: u32 = 0x0403_4B50;
const CENTRAL: u32 = 0x0201_4B50;
const END: u32 = 0x0605_4B50;
const END64: u32 = 0x0606_4B50;
const LOCATOR64: u32 = 0x0706_4B50;
const LOCAL_LEN: u64 = 30;
const CENTRAL_LEN: usize = 46;
const END_LEN: usize = 22;

pub(crate) struct ZipReader<'a> {
    input: Input<'a>,
    inflater: Option<Inflater>,
    /// The central directory: a window of its own, and where it ends.
    dir: Window,
    dir_end: u64,
    /// Bytes in front of the zip data (a self-extracting program); offsets do not count them.
    shift: u64,
    pub entries: u64,
    /// Space the entries seen so far take; more than the file has means that they overlap.
    claimed: u64,
    /// Packed bytes read or skipped.
    pub done: u64,
    current: Option<Current>,
}

struct Current {
    offset: u64,
    method: u16,
    opened: bool,
    packed_left: u64,
    size: u64,
    produced: u64,
    crc: Crc,
    want_crc: u32,
    encrypted: bool,
}

impl<'a> ZipReader<'a> {
    pub fn new(mut input: Input<'a>) -> Result<Self> {
        let size = input.size().ok_or(Error::Unsupported("zip from a stream"))?;
        // the end record is the last thing in the file, followed only by a comment of up to 64 KB
        let tail_at = size.saturating_sub((END_LEN + 0xFFFF) as u64);
        let mut tail = vec![0; (size - tail_at) as usize];
        input.seek(tail_at)?;
        input.read_exact(&mut tail)?;
        let end = (0..(tail.len() + 1).saturating_sub(END_LEN))
            .rev()
            .find(|&i| le32(&tail, i) == END && i + END_LEN + le16(&tail, i + 20) as usize <= tail.len())
            .ok_or(Error::NotArchive)?;
        let e = &tail[end..];
        let mut end_at = tail_at + end as u64;
        let (mut entries, mut dir_len, mut dir_at) = (le16(e, 10) as u64, le32(e, 12) as u64, le32(e, 16) as u64);
        let mut disks = le16(e, 4) as u32 | le16(e, 6) as u32;
        if end >= 20 && le32(&tail, end - 20) == LOCATOR64 {
            let mut r = [0; 56];
            // the record sits right before the locator; its stored position is wrong in a self-extracting file
            let stated = le64(&tail, end - 20 + 8);
            let adjacent = end_at.checked_sub(20 + 56);
            for at in [adjacent, Some(stated)].into_iter().flatten() {
                if input.seek(at).is_ok() && input.read_exact(&mut r).is_ok() && le32(&r, 0) == END64 {
                    end_at = at;
                    break;
                }
            }
            if le32(&r, 0) != END64 {
                return Err(Error::Damaged("zip64 end record"));
            }
            disks = le32(&r, 16) | le32(&r, 20);
            (entries, dir_len, dir_at) = (le64(&r, 32), le64(&r, 40), le64(&r, 48));
        }
        if disks != 0 {
            return Err(Error::Unsupported("zip in several parts"));
        }
        let dir_start = end_at.checked_sub(dir_len).ok_or(Error::Damaged("zip directory"))?;
        let shift = dir_start.checked_sub(dir_at).ok_or(Error::Damaged("zip directory"))?;
        let mut dir = Window::new();
        dir.seek(&*input.src, dir_start)?;
        Ok(ZipReader {
            input,
            inflater: None,
            dir,
            dir_end: end_at,
            shift,
            entries,
            claimed: 0,
            done: 0,
            current: None,
        })
    }

    pub fn next(&mut self) -> Result<Option<Entry>> {
        self.leave();
        if self.dir.pos() >= self.dir_end {
            return Ok(None);
        }
        let src = &mut *self.input.src;
        let mut h = [0; CENTRAL_LEN];
        self.dir.read_exact(src, &mut h)?;
        if le32(&h, 0) != CENTRAL {
            return Err(Error::Damaged("zip directory entry"));
        }
        let mut name = vec![0; le16(&h, 28) as usize];
        self.dir.read_exact(src, &mut name)?;
        let mut extra = vec![0; le16(&h, 30) as usize];
        self.dir.read_exact(src, &mut extra)?;
        let next = self.dir.pos() + le16(&h, 32) as u64;
        self.dir.seek(src, next)?;

        let mut packed = le32(&h, 20) as u64;
        let mut size = le32(&h, 24) as u64;
        let mut offset = le32(&h, 42) as u64;
        let mut mtime = from_dos(le16(&h, 14), le16(&h, 12));
        let mut fields = &extra[..];
        while fields.len() >= 4 {
            let (id, len) = (le16(fields, 0), le16(fields, 2) as usize);
            let Some(mut f) = fields.get(4..4 + len) else { break };
            match id {
                // zip64: only the values that did not fit in 32 bits, in this order
                1 => {
                    for v in [&mut size, &mut packed, &mut offset] {
                        if *v == u32::MAX as u64 {
                            if f.len() < 8 {
                                return Err(Error::Damaged("zip64 field"));
                            }
                            *v = le64(f, 0);
                            f = &f[8..];
                        }
                    }
                }
                // modification time in UTC
                0x5455 if f.len() >= 5 && f[0] & 1 != 0 => mtime = Some(le32(f, 1) as i32 as i64),
                _ => {}
            }
            fields = &fields[4 + len..];
        }

        self.claimed = self.claimed.saturating_add(LOCAL_LEN).saturating_add(packed);
        if self.claimed > self.dir_end {
            return Err(Error::Damaged("zip entries overlap"));
        }
        let name = decode(&name);
        // the upper half of the attributes is a Unix mode when the entry was made on Unix or macOS
        let mode = if matches!(h[5], 3 | 19) { le32(&h, 38) >> 16 } else { 0 };
        let kind = match mode & 0o170000 {
            0o120000 => Kind::Link,
            _ if name.ends_with('/') => Kind::Dir,
            0 | 0o100000 => Kind::File,
            0o040000 => Kind::Dir,
            _ => Kind::Other,
        };
        let encrypted = le16(&h, 8) & 1 != 0;
        self.current = Some(Current {
            offset: offset.checked_add(self.shift).ok_or(Error::Damaged("zip entry position"))?,
            method: le16(&h, 10),
            opened: false,
            packed_left: packed,
            size,
            produced: 0,
            crc: Crc::new(),
            want_crc: le32(&h, 16),
            encrypted,
        });
        Ok(Some(Entry { name, kind, size: Some(size), mtime, executable: mode & 0o111 != 0, encrypted }))
    }

    /// Data of the current entry; 0 at its end, after its size and checksum were verified.
    pub fn read(&mut self, out: &mut [u8]) -> Result<usize> {
        let Some(c) = &mut self.current else { return Ok(0) };
        if !c.opened {
            if c.encrypted {
                return Err(Error::Encrypted);
            }
            if !matches!(c.method, 0 | 8) {
                return Err(Error::Unsupported("zip compression method"));
            }
            let mut h = [0; LOCAL_LEN as usize];
            self.input.seek(c.offset)?;
            self.input.read_exact(&mut h)?;
            if le32(&h, 0) != LOCAL {
                return Err(Error::Damaged("zip entry header"));
            }
            let data = c.offset + LOCAL_LEN + le16(&h, 26) as u64 + le16(&h, 28) as u64;
            self.input.seek(data)?;
            self.inflater.get_or_insert_with(Inflater::new).reset();
            c.opened = true;
        }
        let before = c.packed_left;
        let n = if c.method == 0 {
            let want = (out.len() as u64).min(c.packed_left) as usize;
            let n = self.input.read(&mut out[..want])?;
            if n == 0 && want > 0 {
                return Err(Error::Damaged("the file ends too early"));
            }
            c.packed_left -= n as u64;
            n
        } else {
            let inflater = self.inflater.get_or_insert_with(Inflater::new);
            inflater.read(&mut self.input, &mut c.packed_left, out)?
        };
        self.done += before - c.packed_left;
        c.crc.update(&out[..n]);
        c.produced += n as u64;
        if c.produced > c.size || (n == 0 && !out.is_empty() && (c.produced != c.size || c.crc.value() != c.want_crc)) {
            return Err(Error::Damaged("zip entry checksum"));
        }
        Ok(n)
    }

    /// Leaves the current entry, wherever it is.
    pub fn leave(&mut self) {
        if let Some(c) = self.current.take() {
            self.done += c.packed_left;
        }
    }

    pub fn size(&self) -> Option<u64> {
        self.input.size()
    }
}

/// Above this, sizes and positions go into zip64 fields. Below 2^32 with room for data that grows when deflated.
const LIMIT32: u64 = 0xFF00_0000;

/// Writes entries, then `finish` writes the directory. The directory is kept in memory: about 60 bytes and the
/// name for each entry.
pub(crate) struct ZipWriter {
    deflater: Option<Deflater>,
    pos: u64,
    dir: Vec<u8>,
    entries: u64,
    open: Option<Open>,
}

struct Open {
    entry: Entry,
    at: u64,
    zip64: bool,
    crc: Crc,
    size: u64,
    packed: u64,
}

impl ZipWriter {
    pub fn new() -> Self {
        ZipWriter { deflater: None, pos: 0, dir: Vec::new(), entries: 0, open: None }
    }

    /// Starts an entry. `entry.size` is what the caller expects; it decides whether the entry gets zip64 fields.
    pub fn begin(&mut self, entry: &Entry, sink: &mut dyn Sink) -> Result<()> {
        if entry.name.len() > crate::MAX_PATH {
            return Err(Error::Unsupported("a path that is too long"));
        }
        let zip64 = entry.size.unwrap_or(0) >= LIMIT32;
        let open = Open { entry: entry.clone(), at: self.pos, zip64, crc: Crc::new(), size: 0, packed: 0 };
        // sizes and checksum are filled in by `end`
        let mut h = Vec::from(LOCAL.to_le_bytes());
        self.common(&open, &mut h);
        let extra = if zip64 { 20 } else { 0 };
        h.extend((extra as u16).to_le_bytes());
        h.extend(entry.name.as_bytes());
        if zip64 {
            h.extend([1, 0, 16, 0]);
            h.extend([0; 16]);
        }
        sink.write_all(&h)?;
        self.pos += h.len() as u64;
        if entry.kind == Kind::File {
            self.deflater.get_or_insert_with(Deflater::new).reset();
        }
        self.open = Some(open);
        Ok(())
    }

    pub fn data(&mut self, data: &[u8], sink: &mut dyn Sink) -> Result<()> {
        let (Some(o), Some(d)) = (&mut self.open, &mut self.deflater) else { return Ok(()) };
        o.crc.update(data);
        o.size += data.len() as u64;
        o.packed += d.write(data, false, sink)?;
        if !o.zip64 && o.size.max(o.packed) >= u32::MAX as u64 {
            return Err(Error::Unsupported("a file that grew past 4 GB while it was read"));
        }
        Ok(())
    }

    pub fn end(&mut self, sink: &mut dyn Sink) -> Result<()> {
        let Some(mut o) = self.open.take() else { return Ok(()) };
        if let (Kind::File, Some(d)) = (o.entry.kind, &mut self.deflater) {
            o.packed += d.write(&[], true, sink)?;
        }
        self.pos += o.packed;

        let mut fields = Vec::from(o.crc.value().to_le_bytes());
        if o.zip64 {
            fields.extend([0xFF; 8]);
            let mut sizes = Vec::from(o.size.to_le_bytes());
            sizes.extend(o.packed.to_le_bytes());
            sink.patch(o.at + LOCAL_LEN + o.entry.name.len() as u64 + 4, &sizes)?;
        } else {
            fields.extend((o.packed as u32).to_le_bytes());
            fields.extend((o.size as u32).to_le_bytes());
        }
        sink.patch(o.at + 14, &fields)?;

        let far = o.at >= u32::MAX as u64;
        let mut extra = Vec::new();
        if o.zip64 {
            extra.extend(o.size.to_le_bytes());
            extra.extend(o.packed.to_le_bytes());
        }
        if far {
            extra.extend(o.at.to_le_bytes());
        }
        if !extra.is_empty() {
            extra.splice(0..0, [1, 0, extra.len() as u8, 0]);
        }
        if let Some(t) = o.entry.mtime.and_then(|t| i32::try_from(t).ok()) {
            extra.extend([0x55, 0x54, 5, 0, 1]);
            extra.extend(t.to_le_bytes());
        }
        let mode: u32 = match o.entry.kind {
            Kind::Dir => 0o040755,
            _ if o.entry.executable => 0o100755,
            _ => 0o100644,
        };
        let mut h = Vec::from(CENTRAL.to_le_bytes());
        h.extend([45, 3]); // made by: version 4.5 of the format, Unix
        self.common(&o, &mut h);
        h[16..28].copy_from_slice(&fields);
        h.extend((extra.len() as u16).to_le_bytes());
        h.extend([0; 6]); // comment length, disk, internal attributes
        h.extend((mode << 16 | if o.entry.kind == Kind::Dir { 0x10 } else { 0 }).to_le_bytes());
        h.extend((if far { u32::MAX } else { o.at as u32 }).to_le_bytes());
        h.extend(o.entry.name.as_bytes());
        h.extend(extra);
        self.dir.extend(h);
        self.entries += 1;
        Ok(())
    }

    /// The part that local and central headers share: version needed up to the length of the name.
    fn common(&self, o: &Open, h: &mut Vec<u8>) {
        let (date, time) = to_dos(o.entry.mtime.unwrap_or(0));
        let utf8 = if o.entry.name.is_ascii() { 0 } else { 0x0800u16 };
        let method = if o.entry.kind == Kind::File { 8u16 } else { 0 };
        for v in [if o.zip64 { 45 } else { 20 }, utf8, method, time, date] {
            h.extend(v.to_le_bytes());
        }
        h.extend([0; 12]); // checksum, packed size, size
        h.extend((o.entry.name.len() as u16).to_le_bytes());
    }

    pub fn finish(&mut self, sink: &mut dyn Sink) -> Result<()> {
        let (at, len, n) = (self.pos, self.dir.len() as u64, self.entries);
        sink.write_all(&self.dir)?;
        let mut h = Vec::new();
        if at.max(len) >= u32::MAX as u64 || n >= 0xFFFF {
            h.extend(END64.to_le_bytes());
            h.extend(44u64.to_le_bytes());
            h.extend([45, 3, 45, 0]);
            h.extend([0; 8]);
            for v in [n, n, len, at] {
                h.extend(v.to_le_bytes());
            }
            h.extend(LOCATOR64.to_le_bytes());
            h.extend([0; 4]);
            h.extend((at + len).to_le_bytes());
            h.extend(1u32.to_le_bytes());
        }
        h.extend(END.to_le_bytes());
        h.extend([0; 4]);
        let n16 = (n.min(0xFFFF) as u16).to_le_bytes();
        h.extend([n16, n16].concat());
        h.extend((len.min(u32::MAX as u64) as u32).to_le_bytes());
        h.extend((at.min(u32::MAX as u64) as u32).to_le_bytes());
        h.extend([0; 2]);
        sink.write_all(&h)
    }
}
