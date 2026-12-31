//! The bytes on the pipes. All numbers are little endian.
//!
//! **Request**, client to helper: "TQ", id u32, kind u8, max side u16, length u64. For a picture (kind 0) and
//! for the details of one (kind 2) the `length` bytes of the file follow. For a media file (kind 1) `length` is the file's size and the helper
//! asks for what it needs.
//!
//! **Read**, helper to client, media only: "TG", id u32, position u64, length u32 (at most `READ_MAX`). The
//! helper waits for the answer before anything else: "TD", id u32, status u8, length u32, then the bytes.
//! Status 0 is success, with fewer bytes than asked only at the end of the file. Status 1: the file cannot be
//! read, or the request has used up `READ_TOTAL_MAX`.
//!
//! **Reply**, helper to client: "TR", id u32, status u8, alpha u8, original width u32 and height u32, width u16,
//! height u16, duration i64 (microseconds, -1 when unknown), cover u64, the lengths of title, artist and album
//! (u16 each), those three texts in UTF-8, then `width * height` pixels of 4 bytes (`0xAARRGGBB` when alpha is
//! 1, else the top byte means nothing). Width and height are 0 when there are no pixels. Sizes, duration and
//! texts may be given with any status. A successful reply for details has no pixels, and its title is the
//! text fields of `Details` in the order they are declared, with a line feed between them.

use alloc::string::{String, ToString};
use alloc::vec::Vec;

/// Largest preview side that can be asked for.
pub const SIDE_MAX: u16 = 1024;
/// Largest picture file that is sent. A cover or a photo is far below this.
pub const FILE_MAX: usize = 64 << 20;
/// Most bytes in one answer to a read.
pub const READ_MAX: usize = 1 << 20;
/// Most bytes a helper may read of a media file for one request.
pub const READ_TOTAL_MAX: u64 = 64 << 20;
/// Longest side of a picture or a video frame that a reply may name; a helper sends (0, 0) above it.
pub const ORIGINAL_MAX: u32 = 16384;
/// Longest title, artist or album, in bytes.
pub const TEXT_MAX: usize = 1024;
/// Longest text field of `Details`, in bytes.
pub const DETAIL_MAX: usize = 64;
pub const REQUEST_LEN: usize = 17;
pub const READ_LEN: usize = 18;
pub const DATA_LEN: usize = 11;
pub const REPLY_LEN: usize = 42;

/// Why there is no preview.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Failure {
    /// Damaged, or a part of it could not be read.
    Invalid = 1,
    /// A kind of file, or a feature of it, that is not decoded.
    Unsupported = 2,
    /// Above the limits for file size or pixels.
    TooLarge = 3,
    /// Recognised, but no decoder for it is installed.
    NoDecoder = 4,
    OutOfMemory = 5,
    /// The helper took too long, ended, or answered nonsense. Given by the client only.
    Helper = 100,
    /// The program could not read the file, or it changed meanwhile. Given by the client only.
    Unreadable = 101,
}

impl Failure {
    /// The failures a helper may report.
    pub fn from_status(status: u8) -> Option<Failure> {
        use Failure::*;
        [Invalid, Unsupported, TooLarge, NoDecoder, OutOfMemory].into_iter().find(|f| *f as u8 == status)
    }
}

/// What a media file says about itself.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Media {
    /// Length in microseconds.
    pub duration: Option<u64>,
    /// A number that names the embedded cover, the same for every file that carries that picture, so that a
    /// program can keep one preview for all of them. It is `songfile`'s number; a helper that does not compute
    /// it the same way sends 0, which also means no cover.
    pub cover: u64,
    /// Empty when not known. At most `TEXT_MAX` bytes each.
    pub title: String,
    pub artist: String,
    pub album: String,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, PartialOrd, Ord)]
pub enum Kind {
    /// The whole file is sent.
    #[default]
    Picture = 0,
    /// A song or a video: the helper reads ranges of it.
    Media = 1,
    /// The whole picture file is sent, and the answer is what it says about itself (`Details`), no picture.
    Details = 2,
}

/// What a picture file says about itself. A text field is printable ASCII, at most `DETAIL_MAX` bytes, and
/// empty when not known.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Details {
    /// The size of the upright picture; 0 when not known.
    pub width: u32,
    pub height: u32,
    /// "24 Dec 2026 10:00", local time of the camera.
    pub taken: String,
    /// Maker and model.
    pub camera: String,
    pub lens: String,
    /// "1/125 s" or "2.5 s".
    pub exposure: String,
    /// "f/2.8".
    pub aperture: String,
    /// "400".
    pub iso: String,
    /// "35 mm".
    pub focal: String,
    /// Decimal degrees, latitude first: "10.7769, 106.7009".
    pub position: String,
}

impl Details {
    /// Exposure time, f-number and ISO as the one line that programs show, "1/250 s, f/8, ISO 160". What is not
    /// known is left out.
    pub fn exposure_line(&self) -> String {
        let iso = if self.iso.is_empty() { String::new() } else { alloc::format!("ISO {}", self.iso) };
        let parts = [&self.exposure, &self.aperture, &iso];
        parts.into_iter().filter(|p| !p.is_empty()).map(String::as_str).collect::<Vec<_>>().join(", ")
    }

    /// The text fields as one text of a reply.
    pub(crate) fn join(&self) -> String {
        let d = self;
        let fields = [&d.taken, &d.camera, &d.lens, &d.exposure, &d.aperture, &d.iso, &d.focal, &d.position];
        fields.map(String::as_str).join("\n")
    }

    /// The reverse of `join`. None for anything a well-behaved helper does not send.
    pub(crate) fn split(original: (u32, u32), text: &str) -> Option<Details> {
        let fits = |f: &&str| f.len() <= DETAIL_MAX && f.bytes().all(|c| (0x20..0x7F).contains(&c));
        let fields: Vec<&str> = text.split('\n').take(9).collect();
        let fields: &[&str; 8] = fields.as_slice().try_into().ok()?;
        if !fields.iter().all(fits) {
            return None;
        }
        let [taken, camera, lens, exposure, aperture, iso, focal, position] = fields.map(|f| f.to_string());
        let (width, height) = original;
        Some(Details { width, height, taken, camera, lens, exposure, aperture, iso, focal, position })
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Request {
    pub id: u32,
    pub kind: Kind,
    /// 0 asks for no picture (media only).
    pub max_side: u16,
    pub len: u64,
}

impl Request {
    pub fn encode(&self) -> [u8; REQUEST_LEN] {
        let mut b = [0; REQUEST_LEN];
        b[..2].copy_from_slice(b"TQ");
        b[2..6].copy_from_slice(&self.id.to_le_bytes());
        b[6] = self.kind as u8;
        b[7..9].copy_from_slice(&self.max_side.to_le_bytes());
        b[9..].copy_from_slice(&self.len.to_le_bytes());
        b
    }

    pub fn decode(b: &[u8; REQUEST_LEN]) -> Option<Request> {
        let kind = match b[6] {
            0 => Kind::Picture,
            1 => Kind::Media,
            2 => Kind::Details,
            _ => return None,
        };
        (b[..2] == *b"TQ").then(|| Request { id: u32_at(b, 2), kind, max_side: u16_at(b, 7), len: u64_at(b, 9) })
    }
}

/// A helper's question for a range of the file.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Read {
    pub id: u32,
    pub pos: u64,
    pub len: u32,
}

impl Read {
    pub fn encode(&self) -> [u8; READ_LEN] {
        let mut b = [0; READ_LEN];
        b[..2].copy_from_slice(b"TG");
        b[2..6].copy_from_slice(&self.id.to_le_bytes());
        b[6..14].copy_from_slice(&self.pos.to_le_bytes());
        b[14..].copy_from_slice(&self.len.to_le_bytes());
        b
    }

    pub fn decode(b: &[u8; READ_LEN]) -> Option<Read> {
        (b[..2] == *b"TG").then(|| Read { id: u32_at(b, 2), pos: u64_at(b, 6), len: u32_at(b, 14) })
    }
}

/// The head of the answer to a `Read`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Data {
    pub id: u32,
    pub ok: bool,
    pub len: u32,
}

impl Data {
    pub fn encode(&self) -> [u8; DATA_LEN] {
        let mut b = [0; DATA_LEN];
        b[..2].copy_from_slice(b"TD");
        b[2..6].copy_from_slice(&self.id.to_le_bytes());
        b[6] = u8::from(!self.ok);
        b[7..].copy_from_slice(&self.len.to_le_bytes());
        b
    }

    pub fn decode(b: &[u8; DATA_LEN]) -> Option<Data> {
        (b[..2] == *b"TD" && b[6] <= 1).then(|| Data { id: u32_at(b, 2), ok: b[6] == 0, len: u32_at(b, 7) })
    }
}

/// The fixed part of a reply.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Reply {
    pub id: u32,
    /// 0, or the number of a `Failure`.
    pub status: u8,
    pub alpha: bool,
    /// The size of the picture in the file, upright; 0 when not known.
    pub original: (u32, u32),
    pub size: (u16, u16),
    pub duration: i64,
    pub cover: u64,
    /// Lengths of title, artist and album.
    pub texts: [u16; 3],
}

impl Reply {
    pub fn encode(&self) -> [u8; REPLY_LEN] {
        let mut b = [0; REPLY_LEN];
        b[..2].copy_from_slice(b"TR");
        b[2..6].copy_from_slice(&self.id.to_le_bytes());
        b[6] = self.status;
        b[7] = u8::from(self.alpha);
        b[8..12].copy_from_slice(&self.original.0.to_le_bytes());
        b[12..16].copy_from_slice(&self.original.1.to_le_bytes());
        b[16..18].copy_from_slice(&self.size.0.to_le_bytes());
        b[18..20].copy_from_slice(&self.size.1.to_le_bytes());
        b[20..28].copy_from_slice(&self.duration.to_le_bytes());
        b[28..36].copy_from_slice(&self.cover.to_le_bytes());
        for (n, len) in self.texts.iter().enumerate() {
            b[36 + 2 * n..38 + 2 * n].copy_from_slice(&len.to_le_bytes());
        }
        b
    }

    pub fn decode(b: &[u8; REPLY_LEN]) -> Option<Reply> {
        (b[..2] == *b"TR" && b[7] <= 1).then(|| Reply {
            id: u32_at(b, 2),
            status: b[6],
            alpha: b[7] == 1,
            original: (u32_at(b, 8), u32_at(b, 12)),
            size: (u16_at(b, 16), u16_at(b, 18)),
            duration: u64_at(b, 20) as i64,
            cover: u64_at(b, 28),
            texts: [u16_at(b, 36), u16_at(b, 38), u16_at(b, 40)],
        })
    }
}

fn u16_at(b: &[u8], at: usize) -> u16 {
    u16::from_le_bytes([b[at], b[at + 1]])
}

fn u32_at(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
}

fn u64_at(b: &[u8], at: usize) -> u64 {
    u64::from(u32_at(b, at)) | u64::from(u32_at(b, at + 4)) << 32
}
