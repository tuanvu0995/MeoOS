//! Boxes ("atoms") inside a header that is held in memory: finding them and their bodies. Positions are ranges
//! into that buffer, so the sample tables can stay where they are instead of being copied.

use crate::source::{be32, be64};
use core::ops::Range;

pub type FourCc = [u8; 4];

#[derive(Clone, Debug)]
pub struct Bx {
    pub kind: FourCc,
    /// What follows the box header.
    pub body: Range<usize>,
}

/// The boxes laid end to end in `buf[range]`. Stops at the first one that does not fit.
pub struct Boxes<'a> {
    buf: &'a [u8],
    range: Range<usize>,
}

pub fn boxes(buf: &[u8], range: Range<usize>) -> Boxes<'_> {
    Boxes { buf, range: range.start..range.end.min(buf.len()) }
}

impl Iterator for Boxes<'_> {
    type Item = Bx;

    fn next(&mut self) -> Option<Bx> {
        let at = self.range.start;
        let left = self.range.end.checked_sub(at)?;
        if left < 8 {
            return None;
        }
        let kind = self.buf[at + 4..at + 8].try_into().ok()?;
        let (header, size) = match be32(self.buf, at)? {
            0 => (8, left),
            1 if left >= 16 => (16, usize::try_from(be64(self.buf, at + 8)?).ok()?),
            n => (8, n as usize),
        };
        if size < header || size > left {
            return None;
        }
        self.range.start = at + size;
        Some(Bx { kind, body: at + header..at + size })
    }
}

/// The body of the first box called `kind` directly inside `range`.
pub fn find(buf: &[u8], range: Range<usize>, kind: &FourCc) -> Option<Range<usize>> {
    boxes(buf, range).find(|b| &b.kind == kind).map(|b| b.body)
}

/// Follow a path of box names downwards.
pub fn find_path(buf: &[u8], range: Range<usize>, path: &[&FourCc]) -> Option<Range<usize>> {
    path.iter().try_fold(range, |r, kind| find(buf, r, kind))
}
