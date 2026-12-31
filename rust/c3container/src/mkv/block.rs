//! Blocks: one or more frames of one track, with a timestamp relative to the cluster.

use super::ebml::number;
use crate::source::{Error, Source, Window};
use alloc::vec::Vec;

/// The fixed part of a block.
#[derive(Clone, Copy, Debug)]
pub struct Block {
    pub track: u64,
    /// Relative to the cluster, in timestamp units.
    pub time: i16,
    /// The key frame bit; it only means something in a SimpleBlock.
    pub key: bool,
    lacing: u8,
    /// Where the frames, or the lacing table, begin.
    data: u64,
    end: u64,
}

/// Read the header of the block in `body..end`.
pub fn block<S: Source>(w: &mut Window<S>, body: u64, end: u64) -> Result<Block, Error> {
    let mut b = [0u8; 11];
    let n = end.saturating_sub(body).min(11) as usize;
    w.read(body, &mut b[..n])?;
    let (track, at) = number(&b[..n]).ok_or(Error::Malformed)?;
    let rest = b[..n].get(at..at + 3).ok_or(Error::Malformed)?;
    Ok(Block {
        track: track.ok_or(Error::Malformed)?,
        time: i16::from_be_bytes([rest[0], rest[1]]),
        key: rest[2] & 0x80 != 0,
        lacing: rest[2] >> 1 & 3,
        data: body + at as u64 + 3,
        end,
    })
}

/// Longest lacing table: 255 sizes of at most 8 bytes, or Xiph sizes of a reasonable frame.
const MAX_LACING: u64 = 64 * 1024;

/// Position and size of every frame in a block.
pub fn frames<S: Source>(w: &mut Window<S>, b: &Block, out: &mut Vec<(u64, u64)>) -> Result<(), Error> {
    out.clear();
    if b.lacing == 0 {
        out.push((b.data, b.end - b.data));
        return Ok(());
    }
    let mut table = Vec::new();
    w.read_vec(b.data, (b.end - b.data).min(MAX_LACING), MAX_LACING, &mut table)?;
    let count = usize::from(*table.first().ok_or(Error::Malformed)?) + 1;
    let mut at = 1;
    let mut sizes = Vec::with_capacity(count);
    match b.lacing {
        1 => {
            for _ in 1..count {
                let mut size = 0u64;
                loop {
                    let v = *table.get(at).ok_or(Error::Malformed)?;
                    at += 1;
                    size += u64::from(v);
                    if v != 255 {
                        break;
                    }
                }
                sizes.push(size);
            }
        }
        3 => {
            let mut size = 0i64;
            for i in 1..count {
                let (v, n) = number(table.get(at..).unwrap_or_default()).ok_or(Error::Malformed)?;
                at += n;
                // the first is a size, the others are signed differences around the middle of their range
                let v = v.unwrap_or((1 << (7 * n)) - 1) as i64;
                size = if i == 1 { v } else { size.saturating_add(v - ((1i64 << (7 * n - 1)) - 1)) };
                sizes.push(u64::try_from(size).map_err(|_| Error::Malformed)?);
            }
        }
        _ => {
            let all = b.end - b.data - 1;
            if !all.is_multiple_of(count as u64) {
                return Err(Error::Malformed);
            }
            sizes.resize(count - 1, all / count as u64);
        }
    }
    let mut pos = b.data + at as u64;
    for size in sizes {
        out.push((pos, size));
        pos = pos.checked_add(size).ok_or(Error::Malformed)?;
    }
    // the last frame takes what is left
    out.push((pos, b.end.checked_sub(pos).ok_or(Error::Malformed)?));
    Ok(())
}
