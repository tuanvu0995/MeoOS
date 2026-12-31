//! The sample tables of a track ("stbl"): where each sample lies, when it is shown, and which are key frames.
//! The tables stay in the header buffer in their packed form; a `Cursor` walks them. A two-hour film has about
//! half a million samples, and this way they cost nothing beyond the header itself.

use super::boxes::find;
use crate::source::{be32, be64};
use core::ops::Range;

/// One sample, times in the track's own units.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Sample {
    pub offset: u64,
    pub size: u32,
    /// Decoding time.
    pub dts: i64,
    /// Presentation time.
    pub pts: i64,
    pub duration: u32,
    pub key: bool,
}

/// `count` fixed-size entries starting at `at` in the header buffer.
#[derive(Clone, Copy, Debug, Default)]
struct Table {
    at: usize,
    count: u32,
}

impl Table {
    /// The table in a box body: `skip` bytes, a 32-bit count, then entries of `width` bytes. The count is cut
    /// to what the box holds.
    fn new(buf: &[u8], body: Option<Range<usize>>, skip: usize, width: usize) -> Table {
        let Some(body) = body else { return Table::default() };
        let at = body.start + skip + 4;
        let Some(count) = be32(&buf[..body.end], body.start + skip) else { return Table::default() };
        let fits = (body.end - at) / width;
        Table { at, count: count.min(u32::try_from(fits).unwrap_or(u32::MAX)) }
    }

    fn u32(&self, buf: &[u8], index: u32, width: usize, field: usize) -> Option<u32> {
        if index >= self.count {
            return None;
        }
        be32(buf, self.at + index as usize * width + field)
    }
}

#[derive(Clone, Debug, Default)]
pub struct Tables {
    durations: Table,
    offsets: Table,
    runs: Table,
    sizes: Table,
    size_bits: u8,
    /// Size of every sample when they are all the same, else 0.
    fixed_size: u32,
    samples: u32,
    chunks: Table,
    wide_chunks: bool,
    keys: Table,
    all_key: bool,
    /// Uncompressed sound: samples are single sound frames, so `next` returns runs of them.
    pcm: bool,
}

/// Longest run of uncompressed sound returned at once, in sound frames.
const PCM_RUN: u32 = 1024;

/// How many key frames `seek` steps back over at most. Real files need one or two; the limit keeps a damaged one
/// from walking the whole table.
const MAX_STEPS: u32 = 32;

/// A position in the tables: the sample that `Tables::next` returns.
#[derive(Clone, Copy, Debug, Default)]
pub struct Cursor {
    sample: u32,
    dts: i64,
    duration_entry: u32,
    duration_used: u32,
    offset_entry: u32,
    offset_used: u32,
    run_entry: u32,
    chunk: u32,
    in_chunk: u32,
    /// Bytes from the start of the chunk.
    chunk_bytes: u64,
}

impl Tables {
    /// `frame_size` is the size of one sound frame for uncompressed sound, else 0.
    pub fn new(buf: &[u8], stbl: Range<usize>, frame_size: u32) -> Tables {
        let get = |kind| find(buf, stbl.clone(), kind);
        let mut t = Tables {
            durations: Table::new(buf, get(b"stts"), 4, 8),
            offsets: Table::new(buf, get(b"ctts"), 4, 8),
            runs: Table::new(buf, get(b"stsc"), 4, 12),
            chunks: Table::new(buf, get(b"stco"), 4, 4),
            keys: Table::new(buf, get(b"stss"), 4, 4),
            all_key: get(b"stss").is_none(),
            pcm: frame_size != 0,
            ..Tables::default()
        };
        if let Some(co64) = get(b"co64") {
            t.chunks = Table::new(buf, Some(co64), 4, 8);
            t.wide_chunks = true;
        }
        if let Some(stsz) = get(b"stsz") {
            t.fixed_size = be32(&buf[..stsz.end], stsz.start + 4).unwrap_or(0);
            if t.fixed_size == 0 {
                t.sizes = Table::new(buf, Some(stsz), 8, 4);
                t.size_bits = 32;
                t.samples = t.sizes.count;
            } else {
                t.samples = be32(&buf[..stsz.end], stsz.start + 8).unwrap_or(0);
            }
        } else if let Some(stz2) = get(b"stz2") {
            let bits = buf.get(stz2.start + 7).copied().unwrap_or(0);
            if matches!(bits, 8 | 16) {
                t.sizes = Table::new(buf, Some(stz2), 8, usize::from(bits) / 8);
                t.size_bits = bits;
                t.samples = t.sizes.count;
            }
        }
        if t.pcm {
            t.fixed_size = frame_size;
        }
        t
    }

    pub fn is_empty(&self) -> bool {
        self.samples == 0
    }

    fn size(&self, buf: &[u8], sample: u32) -> Option<u32> {
        if self.fixed_size != 0 {
            return Some(self.fixed_size);
        }
        let i = sample as usize;
        match self.size_bits {
            32 => be32(buf, self.sizes.at + i * 4),
            16 => crate::source::be16(buf, self.sizes.at + i * 2).map(u32::from),
            _ => buf.get(self.sizes.at + i).map(|&b| u32::from(b)),
        }
    }

    fn chunk_offset(&self, buf: &[u8], chunk: u32) -> Option<u64> {
        if chunk >= self.chunks.count {
            return None;
        }
        if self.wide_chunks {
            be64(buf, self.chunks.at + chunk as usize * 8)
        } else {
            be32(buf, self.chunks.at + chunk as usize * 4).map(u64::from)
        }
    }

    /// Whether `sample` (from 0) is a key frame, and the last key frame at or before it.
    fn key_at_or_before(&self, buf: &[u8], sample: u32) -> Option<u32> {
        if self.all_key {
            return Some(sample);
        }
        // the table is sorted and counts samples from 1
        let (mut lo, mut hi) = (0, self.keys.count);
        while lo < hi {
            let mid = lo + (hi - lo) / 2;
            if self.keys.u32(buf, mid, 4, 0)? <= sample.saturating_add(1) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        self.keys.u32(buf, lo.checked_sub(1)?, 4, 0)?.checked_sub(1)
    }

    fn samples_per_chunk(&self, buf: &[u8], c: &Cursor) -> Option<u32> {
        self.runs.u32(buf, c.run_entry, 12, 4)
    }

    /// Move to the start of the next chunk.
    fn next_chunk(&self, buf: &[u8], c: &mut Cursor) {
        c.chunk += 1;
        c.in_chunk = 0;
        c.chunk_bytes = 0;
        // runs count chunks from 1
        while self.runs.u32(buf, c.run_entry + 1, 12, 0).is_some_and(|first| first <= c.chunk + 1) {
            c.run_entry += 1;
        }
    }

    /// The sample at the cursor, which moves on. `None` at the end of the tables or where they stop making sense.
    pub fn next(&self, buf: &[u8], c: &mut Cursor) -> Option<Sample> {
        if c.sample >= self.samples {
            return None;
        }
        while c.in_chunk >= self.samples_per_chunk(buf, c)? {
            if c.chunk >= self.chunks.count {
                return None;
            }
            self.next_chunk(buf, c);
        }
        while c.duration_used >= self.durations.u32(buf, c.duration_entry, 8, 0)? {
            c.duration_entry += 1;
            c.duration_used = 0;
        }
        let duration = self.durations.u32(buf, c.duration_entry, 8, 4)?;
        let run = if self.pcm {
            let in_chunk = self.samples_per_chunk(buf, c)? - c.in_chunk;
            let same = self.durations.u32(buf, c.duration_entry, 8, 0)? - c.duration_used;
            in_chunk.min(same).min(self.samples - c.sample).min(PCM_RUN)
        } else {
            1
        };
        let size = self.size(buf, c.sample)?.checked_mul(run)?;
        let offset = self.chunk_offset(buf, c.chunk)?.checked_add(c.chunk_bytes)?;
        let duration = duration.saturating_mul(run);
        let sample = Sample {
            offset,
            size,
            dts: c.dts,
            pts: c.dts.saturating_add(self.composition_offset(buf, c)),
            duration,
            key: self.key_at_or_before(buf, c.sample) == Some(c.sample),
        };
        c.sample += run;
        c.in_chunk += run;
        c.chunk_bytes += u64::from(size);
        c.duration_used += run;
        c.dts = c.dts.saturating_add(i64::from(duration));
        Some(sample)
    }

    /// The composition offset of the sample at the cursor; moves the cursor's place in that table.
    fn composition_offset(&self, buf: &[u8], c: &mut Cursor) -> i64 {
        while let Some(count) = self.offsets.u32(buf, c.offset_entry, 8, 0) {
            if c.offset_used < count {
                c.offset_used += 1;
                // signed in version 1, and in practice in version 0 as well
                return self.offsets.u32(buf, c.offset_entry, 8, 4).map_or(0, |v| i64::from(v as i32));
            }
            c.offset_entry += 1;
            c.offset_used = 0;
        }
        0
    }

    /// A cursor at `sample`. Walks the packed tables, not the samples.
    fn cursor_at(&self, buf: &[u8], sample: u32) -> Option<Cursor> {
        let mut c = Cursor { sample, ..Cursor::default() };
        let mut left = sample;
        while let Some(count) = self.durations.u32(buf, c.duration_entry, 8, 0) {
            let delta = i64::from(self.durations.u32(buf, c.duration_entry, 8, 4)?);
            let n = left.min(count);
            c.dts = c.dts.saturating_add(i64::from(n).saturating_mul(delta));
            left -= n;
            c.duration_used = n;
            if left == 0 {
                break;
            }
            c.duration_entry += 1;
        }
        left = sample;
        while let Some(count) = self.offsets.u32(buf, c.offset_entry, 8, 0) {
            c.offset_used = left.min(count);
            left -= c.offset_used;
            if left == 0 {
                break;
            }
            c.offset_entry += 1;
        }
        left = sample;
        loop {
            let per_chunk = self.samples_per_chunk(buf, &c)?;
            let last = match self.runs.u32(buf, c.run_entry + 1, 12, 0) {
                Some(first) => first.checked_sub(1)?.min(self.chunks.count),
                None => self.chunks.count,
            };
            let chunks = last.checked_sub(c.chunk)?;
            if per_chunk != 0 && left / per_chunk < chunks {
                c.chunk += left / per_chunk;
                c.in_chunk = left % per_chunk;
                break;
            }
            left -= per_chunk.checked_mul(chunks)?;
            c.chunk = last;
            c.run_entry += 1;
        }
        if self.fixed_size != 0 {
            c.chunk_bytes = u64::from(c.in_chunk) * u64::from(self.fixed_size);
        } else {
            for i in sample - c.in_chunk..sample {
                c.chunk_bytes += u64::from(self.size(buf, i)?);
            }
        }
        Some(c)
    }

    /// The sample whose decoding time is the last one at or before `dts`.
    fn sample_at(&self, buf: &[u8], dts: i64) -> u32 {
        let (mut sample, mut time, mut i) = (0u32, 0i64, 0);
        while let (Some(count), Some(delta)) =
            (self.durations.u32(buf, i, 8, 0), self.durations.u32(buf, i, 8, 4))
        {
            let end = time.saturating_add(i64::from(count).saturating_mul(i64::from(delta)));
            if delta != 0 && dts < end {
                sample = sample.saturating_add(((dts - time).max(0) / i64::from(delta)) as u32);
                return sample.min(self.samples - 1);
            }
            sample = sample.saturating_add(count);
            time = end;
            i += 1;
        }
        self.samples - 1
    }

    /// A cursor at the last key frame shown at or before `pts`, else at the first key frame, else at the start.
    pub fn seek(&self, buf: &[u8], pts: i64) -> Option<Cursor> {
        if self.is_empty() {
            return None;
        }
        let mut from = self.sample_at(buf, pts);
        let mut steps = 0;
        loop {
            let Some(key) = self.key_at_or_before(buf, from) else { return self.cursor_at(buf, 0) };
            let c = self.cursor_at(buf, key)?;
            // a key frame can be shown later than its decoding time says: step back until it fits
            let shown = self.next(buf, &mut c.clone())?.pts;
            steps += 1;
            if shown <= pts || key == 0 || steps == MAX_STEPS {
                return Some(c);
            }
            from = key - 1;
        }
    }

    /// Duration of the first sample, or 0.
    pub fn usual_duration(&self, buf: &[u8]) -> u32 {
        self.durations.u32(buf, 0, 8, 4).unwrap_or(0)
    }

    /// Where the tables end, in the track's units.
    pub fn end(&self, buf: &[u8]) -> i64 {
        (0..self.durations.count).fold(0i64, |t, i| {
            let n = self.durations.u32(buf, i, 8, 0).unwrap_or(0);
            let d = self.durations.u32(buf, i, 8, 4).unwrap_or(0);
            t.saturating_add(i64::from(n).saturating_mul(i64::from(d)))
        })
    }
}
