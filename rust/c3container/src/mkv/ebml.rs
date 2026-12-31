//! EBML, the element format under Matroska: an identifier, a size, and a body, both numbers stored in 1 to 8
//! bytes with the length in the leading bits of the first one.

use crate::source::{Error, Source, Window};
use alloc::string::{String, ToString};

/// Identifiers are written with their length bits, as the specification lists them.
pub mod id {
    pub const EBML: u32 = 0x1A45_DFA3;
    pub const DOC_TYPE: u32 = 0x4282;
    pub const VOID: u32 = 0xEC;
    pub const CRC: u32 = 0xBF;
    pub const SEGMENT: u32 = 0x1853_8067;
    pub const SEEK_HEAD: u32 = 0x114D_9B74;
    pub const SEEK: u32 = 0x4DBB;
    pub const SEEK_ID: u32 = 0x53AB;
    pub const SEEK_POSITION: u32 = 0x53AC;
    pub const INFO: u32 = 0x1549_A966;
    pub const TIMESTAMP_SCALE: u32 = 0x2A_D7B1;
    pub const DURATION: u32 = 0x4489;
    pub const TRACKS: u32 = 0x1654_AE6B;
    pub const TRACK_ENTRY: u32 = 0xAE;
    pub const TRACK_NUMBER: u32 = 0xD7;
    pub const TRACK_TYPE: u32 = 0x83;
    pub const FLAG_DEFAULT: u32 = 0x88;
    pub const DEFAULT_DURATION: u32 = 0x23_E383;
    pub const NAME: u32 = 0x536E;
    pub const LANGUAGE: u32 = 0x22_B59C;
    pub const LANGUAGE_BCP47: u32 = 0x22_B59D;
    pub const CODEC_ID: u32 = 0x86;
    pub const CODEC_PRIVATE: u32 = 0x63A2;
    pub const CODEC_DELAY: u32 = 0x56AA;
    pub const SEEK_PRE_ROLL: u32 = 0x56BB;
    pub const VIDEO: u32 = 0xE0;
    pub const PIXEL_WIDTH: u32 = 0xB0;
    pub const PIXEL_HEIGHT: u32 = 0xBA;
    pub const DISPLAY_WIDTH: u32 = 0x54B0;
    pub const DISPLAY_HEIGHT: u32 = 0x54BA;
    pub const DISPLAY_UNIT: u32 = 0x54B2;
    pub const PROJECTION: u32 = 0x7670;
    pub const PROJECTION_ROLL: u32 = 0x7675;
    pub const AUDIO: u32 = 0xE1;
    pub const SAMPLING_FREQUENCY: u32 = 0xB5;
    pub const CHANNELS: u32 = 0x9F;
    pub const BIT_DEPTH: u32 = 0x6264;
    pub const CONTENT_ENCODINGS: u32 = 0x6D80;
    pub const CONTENT_ENCODING: u32 = 0x6240;
    pub const CONTENT_ENCODING_TYPE: u32 = 0x5033;
    pub const CONTENT_ENCODING_SCOPE: u32 = 0x5032;
    pub const CONTENT_COMPRESSION: u32 = 0x5034;
    pub const CONTENT_COMP_ALGO: u32 = 0x4254;
    pub const CONTENT_COMP_SETTINGS: u32 = 0x4255;
    pub const CLUSTER: u32 = 0x1F43_B675;
    pub const TIMESTAMP: u32 = 0xE7;
    pub const SIMPLE_BLOCK: u32 = 0xA3;
    pub const BLOCK_GROUP: u32 = 0xA0;
    pub const BLOCK: u32 = 0xA1;
    pub const BLOCK_DURATION: u32 = 0x9B;
    pub const REFERENCE_BLOCK: u32 = 0xFB;
    pub const DISCARD_PADDING: u32 = 0x75A2;
    pub const CUES: u32 = 0x1C53_BB6B;
    pub const CUE_POINT: u32 = 0xBB;
    pub const CUE_TIME: u32 = 0xB3;
    pub const CUE_TRACK_POSITIONS: u32 = 0xB7;
    pub const CUE_TRACK: u32 = 0xF7;
    pub const CUE_CLUSTER_POSITION: u32 = 0xF1;
    pub const TAGS: u32 = 0x1254_C367;
    pub const CHAPTERS: u32 = 0x1043_A770;
    pub const ATTACHMENTS: u32 = 0x1941_A469;
}

/// Longest element header: 4 bytes of identifier, 8 of size.
pub const MAX_HEADER: usize = 12;

/// An element in the file.
#[derive(Clone, Copy, Debug)]
pub struct Element {
    pub id: u32,
    pub body: u64,
    /// `None` for an element of unknown size, which ends where something begins that cannot be inside it.
    pub end: Option<u64>,
}

/// A variable-length number at the start of `b` and its length in bytes. The number is `None` when all its bits
/// are ones, which means "unknown".
pub fn number(b: &[u8]) -> Option<(Option<u64>, usize)> {
    let first = *b.first()?;
    let len = first.leading_zeros() as usize + 1;
    if len > 8 {
        return None;
    }
    let mut v = u64::from(first) & (0xFF >> len);
    for &x in b.get(1..len)? {
        v = v << 8 | u64::from(x);
    }
    let ones = (1u64 << (7 * len)) - 1;
    Some((if v == ones { None } else { Some(v) }, len))
}

/// Identifier and size at the start of `b`: (identifier, size, header length).
fn header(b: &[u8]) -> Option<(u32, Option<u64>, usize)> {
    let n = b.first()?.leading_zeros() as usize + 1;
    if n > 4 {
        return None;
    }
    let id = b.get(..n)?.iter().fold(0u32, |v, &x| v << 8 | u32::from(x));
    let (size, m) = number(&b[n..])?;
    Some((id, size, n + m))
}

/// The element at `at` in the file. `limit` is the end of what holds it.
pub fn element<S: Source>(w: &mut Window<S>, at: u64, limit: u64) -> Result<Element, Error> {
    let mut b = [0u8; MAX_HEADER];
    let left = limit.min(w.len()).saturating_sub(at).min(MAX_HEADER as u64) as usize;
    if left == 0 {
        return Err(Error::Truncated);
    }
    w.read(at, &mut b[..left])?;
    let short = if left < MAX_HEADER { Error::Truncated } else { Error::Malformed };
    let (id, size, n) = header(&b[..left]).ok_or(short)?;
    let body = at + n as u64;
    let end = match size {
        Some(s) => Some(body.checked_add(s).ok_or(Error::Malformed)?),
        None => None,
    };
    Ok(Element { id, body, end })
}

/// The elements laid end to end in a byte slice, as (identifier, body). Stops at the first that does not fit.
pub struct Elements<'a>(pub &'a [u8]);

impl<'a> Iterator for Elements<'a> {
    type Item = (u32, &'a [u8]);

    fn next(&mut self) -> Option<Self::Item> {
        let (id, size, n) = header(self.0)?;
        let rest = &self.0[n..];
        let size = match size {
            Some(s) => usize::try_from(s).ok().filter(|&s| s <= rest.len())?,
            None => rest.len(),
        };
        let (body, next) = rest.split_at(size);
        self.0 = next;
        Some((id, body))
    }
}

pub fn uint(b: &[u8]) -> u64 {
    b.iter().take(8).fold(0, |v, &x| v << 8 | u64::from(x))
}

pub fn int(b: &[u8]) -> i64 {
    let sign = if b.first().is_some_and(|&x| x & 0x80 != 0) { -1 } else { 0 };
    b.iter().take(8).fold(sign, |v, &x| v << 8 | i64::from(x))
}

pub fn float(b: &[u8]) -> f64 {
    if let Ok(b) = b.try_into() {
        f64::from(f32::from_be_bytes(b))
    } else if let Ok(b) = b.try_into() {
        f64::from_be_bytes(b)
    } else {
        0.0
    }
}

/// Text, which may be padded with zero bytes.
pub fn text(b: &[u8]) -> String {
    let end = b.iter().position(|&c| c == 0).unwrap_or(b.len());
    String::from_utf8_lossy(&b[..end]).to_string()
}
