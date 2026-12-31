//! Movie fragments ("moof"): files written in pieces, as streaming sites and some recorders produce them. Each
//! fragment carries its own small sample table, which is unpacked into `Sample`s.

use super::boxes::{boxes, find};
use super::tables::Sample;
use crate::source::{be32, be64, Error};
use alloc::vec::Vec;
use core::ops::Range;

/// Per-track values from "trex" that a fragment may leave out.
#[derive(Clone, Copy, Debug, Default)]
pub struct Defaults {
    pub track: u32,
    pub duration: u32,
    pub size: u32,
    pub flags: u32,
}

/// Most samples accepted from one fragment.
const MAX_SAMPLES: usize = 1 << 17;

/// The defaults of every track, from "mvex".
pub fn defaults(buf: &[u8], moov: Range<usize>) -> Vec<Defaults> {
    let Some(mvex) = find(buf, moov, b"mvex") else { return Vec::new() };
    boxes(buf, mvex)
        .filter(|b| &b.kind == b"trex")
        .filter_map(|b| {
            let b = &buf[b.body];
            Some(Defaults { track: be32(b, 4)?, duration: be32(b, 12)?, size: be32(b, 16)?, flags: be32(b, 20)? })
        })
        .collect()
}

/// The samples of one track in one fragment.
pub struct TrackRun {
    pub track: u32,
    /// Decoding time of the first sample, when the fragment states it. The samples count from 0 otherwise.
    pub start: Option<i64>,
    /// Sum of the durations.
    pub length: i64,
    pub samples: Vec<Sample>,
}

/// Unpack a fragment. `buf` is the body of a "moof" box that starts at file position `moof`.
pub fn parse(buf: &[u8], moof: u64, defaults: &[Defaults]) -> Result<Vec<TrackRun>, Error> {
    let mut runs = Vec::new();
    let mut total = 0;
    for traf in boxes(buf, 0..buf.len()).filter(|b| &b.kind == b"traf") {
        let run = track_run(buf, traf.body, moof, defaults, &mut total).ok_or(Error::Malformed)?;
        runs.push(run);
    }
    Ok(runs)
}

/// Reads 32-bit fields one after the other.
struct Fields<'a> {
    buf: &'a [u8],
    at: usize,
}

impl Fields<'_> {
    fn next(&mut self) -> Option<u32> {
        let v = be32(self.buf, self.at)?;
        self.at += 4;
        Some(v)
    }
    fn next_if(&mut self, present: bool, otherwise: u32) -> Option<u32> {
        if present { self.next() } else { Some(otherwise) }
    }
}

fn track_run(
    buf: &[u8], traf: Range<usize>, moof: u64, defaults: &[Defaults], total: &mut usize,
) -> Option<TrackRun> {
    let mut f = Fields { buf: &buf[find(buf, traf.clone(), b"tfhd")?], at: 0 };
    let flags = f.next()?;
    let track = f.next()?;
    let mut d = defaults.iter().find(|d| d.track == track).copied().unwrap_or_default();
    let mut base = moof;
    if flags & 0x01 != 0 {
        base = u64::from(f.next()?) << 32 | u64::from(f.next()?);
    }
    f.next_if(flags & 0x02 != 0, 0)?;
    d.duration = f.next_if(flags & 0x08 != 0, d.duration)?;
    d.size = f.next_if(flags & 0x10 != 0, d.size)?;
    d.flags = f.next_if(flags & 0x20 != 0, d.flags)?;

    let start = find(buf, traf.clone(), b"tfdt").and_then(|r| {
        let b = &buf[r];
        if b.first() == Some(&1) { be64(b, 4) } else { be32(b, 4).map(u64::from) }
    });
    let start = start.map(|v| i64::try_from(v).unwrap_or(i64::MAX));
    let mut dts = start.unwrap_or(0);
    let mut offset = base;
    let mut samples = Vec::new();
    for trun in boxes(buf, traf).filter(|b| &b.kind == b"trun") {
        let mut f = Fields { buf: &buf[trun.body], at: 0 };
        let flags = f.next()?;
        let count = f.next()? as usize;
        if flags & 0x01 != 0 {
            offset = base.checked_add_signed(i64::from(f.next()? as i32))?;
        }
        let first_flags = f.next_if(flags & 0x04 != 0, 0)?;
        *total += count;
        if *total > MAX_SAMPLES {
            return None;
        }
        for i in 0..count {
            let duration = f.next_if(flags & 0x100 != 0, d.duration)?;
            let size = f.next_if(flags & 0x200 != 0, d.size)?;
            let mut sample_flags = f.next_if(flags & 0x400 != 0, d.flags)?;
            if i == 0 && flags & 0x04 != 0 {
                sample_flags = first_flags;
            }
            let shift = f.next_if(flags & 0x800 != 0, 0)? as i32;
            samples.push(Sample {
                offset,
                size,
                dts,
                pts: dts.saturating_add(i64::from(shift)),
                duration,
                key: sample_flags & 0x1_0000 == 0,
            });
            offset = offset.checked_add(u64::from(size))?;
            dts = dts.saturating_add(i64::from(duration));
        }
    }
    Some(TrackRun { track, start, length: dts.saturating_sub(start.unwrap_or(0)), samples })
}
