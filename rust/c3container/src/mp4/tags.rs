//! Tags of music files: "moov/udta/meta/ilst", a list of items named by four characters, each with one or more
//! "data" boxes. What the names mean is left to the caller.

use super::boxes::{boxes, find_path, FourCc};
use crate::source::be32;
use alloc::vec::Vec;

/// One value of one tag, borrowed from the file's header.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Tag<'a> {
    /// For example "\xA9nam" for the title or "covr" for a cover picture. A key can come more than once.
    pub key: FourCc,
    /// Type of the value: 0 is binary, 1 UTF-8 text, 13 JPEG, 14 PNG, 21 a signed big-endian integer.
    pub kind: u32,
    pub value: &'a [u8],
}

/// Most tags returned.
const MAX_TAGS: usize = 1024;

/// The tags in a "moov" body.
pub fn tags(buf: &[u8]) -> Vec<Tag<'_>> {
    let Some(mut meta) = find_path(buf, 0..buf.len(), &[b"udta", b"meta"]) else { return Vec::new() };
    // QuickTime leaves out the four bytes of version and flags
    if buf[meta.clone()].get(4..8) != Some(b"hdlr") {
        meta.start = (meta.start + 4).min(meta.end);
    }
    let Some(ilst) = find_path(buf, meta, &[b"ilst"]) else { return Vec::new() };
    boxes(buf, ilst)
        .flat_map(|item| {
            boxes(buf, item.body).filter(|b| &b.kind == b"data").filter_map(move |b| {
                let b = &buf[b.body];
                // the second field is a country and language, always 0 in practice
                Some(Tag { key: item.kind, kind: be32(b, 0)? & 0xFF_FFFF, value: b.get(8..)? })
            })
        })
        .take(MAX_TAGS)
        .collect()
}
