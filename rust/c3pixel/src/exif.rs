//! The little that is read from a photo's EXIF data, and the little that is written back after an edit.
//!
//! What every picture needs is in [`Exif`]. How and where a photo was taken is in [`Shot`], which is only read
//! when somebody asks about one file, and is never written back.
//!
//! An edited photo does not get its old EXIF block. That block holds a small copy of the picture as it was
//! before the edit, so a crop would not remove what was cut off, and often the place where it was taken. The
//! new block holds the camera, the date and an upright orientation.

use crate::orient::Orientation;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

const MAKE: u16 = 0x010F;
const MODEL: u16 = 0x0110;
const ORIENTATION: u16 = 0x0112;
const DATE: u16 = 0x0132;
const SUB_IFD: u16 = 0x8769;
const THUMB_AT: u16 = 0x0201;
const THUMB_LEN: u16 = 0x0202;
const DATE_TAKEN: u16 = 0x9003;
const GPS_IFD: u16 = 0x8825;
const EXPOSURE: u16 = 0x829A;
const F_NUMBER: u16 = 0x829D;
const ISO: u16 = 0x8827;
const FOCAL_LENGTH: u16 = 0x920A;
const LENS_MODEL: u16 = 0xA434;
// In the GPS directory.
const LATITUDE_REF: u16 = 1;
const LATITUDE: u16 = 2;
const LONGITUDE_REF: u16 = 3;
const LONGITUDE: u16 = 4;
// Kinds of values.
const ASCII: u16 = 2;
const SHORT: u16 = 3;
const LONG: u16 = 4;
const RATIONAL: u16 = 5;
/// Longest text that is kept.
const TEXT_MAX: usize = 64;

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Exif {
    pub orientation: Orientation,
    /// Camera maker and model, without a closing zero byte; empty when not known.
    pub make: Vec<u8>,
    pub model: Vec<u8>,
    /// "YYYY:MM:DD HH:MM:SS", when the photo was taken; empty when not known.
    pub taken: Vec<u8>,
}

/// How and where a photo was taken, as text that can be shown. Every field is printable ASCII, at most 64
/// bytes, and empty when the file does not say or says nonsense.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Shot {
    pub lens: Vec<u8>,
    /// "1/125 s" or "2.5 s".
    pub exposure: Vec<u8>,
    /// "f/2.8".
    pub aperture: Vec<u8>,
    /// The sensitivity as a plain number, "400".
    pub iso: Vec<u8>,
    /// "35 mm".
    pub focal: Vec<u8>,
    /// Latitude and longitude in decimal degrees, north and east positive: "10.7769, 106.7009".
    pub position: Vec<u8>,
}

struct Tiff<'a> {
    data: &'a [u8],
    big: bool,
}

impl<'a> Tiff<'a> {
    /// The structure and the position of its first directory; None when the header is not that of TIFF.
    fn open(data: &'a [u8]) -> Option<(Tiff<'a>, usize)> {
        let t = Tiff { data, big: data.first() == Some(&b'M') };
        let dir = t.u32(4)? as usize;
        (t.u16(2) == Some(42) && dir <= data.len()).then_some((t, dir))
    }

    fn u16(&self, at: usize) -> Option<u16> {
        let b = self.data.get(at..at.checked_add(2)?)?.try_into().ok()?;
        Some(if self.big { u16::from_be_bytes(b) } else { u16::from_le_bytes(b) })
    }

    fn u32(&self, at: usize) -> Option<u32> {
        let b = self.data.get(at..at.checked_add(4)?)?.try_into().ok()?;
        Some(if self.big { u32::from_be_bytes(b) } else { u32::from_le_bytes(b) })
    }

    /// Position of the entry for `tag` in the directory at `dir`.
    fn find(&self, dir: usize, tag: u16) -> Option<usize> {
        let n = usize::from(self.u16(dir)?);
        (0..n).map(|i| dir.saturating_add(2 + 12 * i)).find(|&at| self.u16(at) == Some(tag))
    }

    fn text(&self, dir: usize, tag: u16) -> Option<Vec<u8>> {
        let at = self.find(dir, tag)?;
        let len = self.u32(at + 4)? as usize;
        let from = if len <= 4 { at + 8 } else { self.u32(at + 8)? as usize };
        if self.u16(at + 2)? != ASCII {
            return None;
        }
        let s = self.data.get(from..from.checked_add(len)?)?;
        Some(s.iter().copied().take_while(|c| (0x20..0x7F).contains(c)).take(TEXT_MAX).collect())
    }

    /// The directory that the entry `tag` of `dir` points to.
    fn sub(&self, dir: usize, tag: u16) -> Option<usize> {
        let at = self.find(dir, tag)?;
        Some(self.u32(at + 8)? as usize).filter(|&d| d < self.data.len())
    }

    /// The first number of a `SHORT` or `LONG` entry.
    fn number(&self, dir: usize, tag: u16) -> Option<u32> {
        let at = self.find(dir, tag)?;
        let count = self.u32(at + 4)? as usize;
        let (kind, size) = (self.u16(at + 2)?, if self.u16(at + 2)? == SHORT { 2 } else { 4 });
        if count == 0 || !(kind == SHORT || kind == LONG) {
            return None;
        }
        // Values of more than four bytes are elsewhere.
        let from = if count.saturating_mul(size) <= 4 { at + 8 } else { self.u32(at + 8)? as usize };
        if kind == SHORT {
            self.u16(from).map(u32::from)
        } else {
            self.u32(from)
        }
    }

    /// The first `N` fractions of a `RATIONAL` entry, none of them with a zero below the line.
    fn fractions<const N: usize>(&self, dir: usize, tag: u16) -> Option<[(u64, u64); N]> {
        let at = self.find(dir, tag)?;
        if self.u16(at + 2)? != RATIONAL || (self.u32(at + 4)? as usize) < N {
            return None;
        }
        let from = self.u32(at + 8)? as usize;
        let mut out = [(0, 0); N];
        for (i, f) in out.iter_mut().enumerate() {
            let p = from.checked_add(8 * i)?;
            *f = (u64::from(self.u32(p)?), u64::from(self.u32(p.checked_add(4)?)?));
            if f.1 == 0 {
                return None;
            }
        }
        Some(out)
    }

    /// Degrees, minutes and seconds of the GPS directory as ten-thousandths of a degree, with the sign that
    /// the letter in `reference` gives.
    fn angle(&self, gps: usize, reference: u16, tag: u16, signs: [u8; 2], most: u64) -> Option<(bool, u64)> {
        /// Parts of a degree that are summed: more than are shown, so that the parts do not add up errors.
        const UNIT: u64 = 10_000_000;
        let letter = *self.text(gps, reference)?.first()?;
        let negative = signs.iter().position(|&s| s == letter)? == 1;
        let parts = self.fractions::<3>(gps, tag)?;
        let mut sum = 0u64;
        for ((n, d), per_degree) in parts.into_iter().zip([1u64, 60, 3600]) {
            // At most 2^32 * UNIT, which fits.
            let value = n * UNIT / d / per_degree;
            if value > most * UNIT {
                return None;
            }
            sum += value;
        }
        let value = (sum + UNIT / 20_000) / (UNIT / 10_000);
        (value <= most * 10_000).then_some((negative, value))
    }

    fn position(&self, gps: usize) -> Option<Vec<u8>> {
        let lat = self.angle(gps, LATITUDE_REF, LATITUDE, *b"NS", 90)?;
        let lon = self.angle(gps, LONGITUDE_REF, LONGITUDE, *b"EW", 180)?;
        let text = |(negative, v): (bool, u64)| {
            let sign = if negative && v > 0 { "-" } else { "" };
            format!("{sign}{}.{:04}", v / 10_000, v % 10_000)
        };
        Some(format!("{}, {}", text(lat), text(lon)).into_bytes())
    }
}

/// `n / d` rounded to one decimal place, without a ".0". `d` is not zero.
fn decimal((n, d): (u64, u64)) -> String {
    let tenths = (n * 10 + d / 2) / d;
    match tenths % 10 {
        0 => format!("{}", tenths / 10),
        t => format!("{}.{t}", tenths / 10),
    }
}

/// An exposure time: a fraction for a quarter of a second and less, else seconds.
fn seconds((n, d): (u64, u64)) -> String {
    if n * 4 <= d {
        format!("1/{} s", (d + n / 2) / n)
    } else {
        format!("{} s", decimal((n, d)))
    }
}

/// The TIFF structure in a PNG file's `eXIf` chunk. Checksums are not looked at: every offset in the block is
/// checked when it is read.
fn png_block(data: &[u8]) -> Option<&[u8]> {
    let mut rest = data.strip_prefix(b"\x89PNG\r\n\x1a\n")?;
    while let Some((&[l0, l1, l2, l3, kind @ ..], tail)) = rest.split_first_chunk::<8>() {
        let len = u32::from_be_bytes([l0, l1, l2, l3]) as usize;
        match &kind {
            b"eXIf" => return tail.get(..len),
            b"IEND" => break,
            _ => rest = tail.get(len.checked_add(4)?..)?,
        }
    }
    None
}

/// The EXIF block (the TIFF structure) of a JPEG or PNG file, for [`Exif::parse`] and [`Shot::parse`].
pub fn block_of(data: &[u8]) -> Option<&[u8]> {
    if data.starts_with(&[0xFF, 0xD8]) {
        block(data)
    } else {
        png_block(data)
    }
}

/// The TIFF structure in a JPEG file's EXIF segment.
fn block(data: &[u8]) -> Option<&[u8]> {
    let mut at = 2;
    while let Some(&[0xFF, marker, l0, l1]) = data.get(at..).and_then(|s| s.first_chunk()) {
        let end = at + 2 + usize::from(u16::from_be_bytes([l0, l1]));
        if marker == 0xDA || end < at + 4 {
            break;
        }
        if marker == 0xE1 {
            if let Some(tiff) = data.get(at + 4..end).and_then(|b| b.strip_prefix(b"Exif\0\0")) {
                return Some(tiff);
            }
        }
        at = end;
    }
    None
}

/// The small copy that cameras store in the EXIF block of a JPEG file: itself a JPEG file, stored the same way
/// round as the picture.
pub fn thumbnail(data: &[u8]) -> Option<&[u8]> {
    let tiff = block(data)?;
    let t = Tiff { data: tiff, big: tiff.first() == Some(&b'M') };
    let first = t.u32(4)? as usize;
    // The second directory follows the entries of the first.
    let after = first.checked_add(2 + 12 * usize::from(t.u16(first)?))?;
    let second = t.u32(after)? as usize;
    if second == 0 {
        return None;
    }
    let value = |tag| t.find(second, tag).and_then(|at| t.u32(at + 8)).map(|v| v as usize);
    let (from, len) = (value(THUMB_AT)?, value(THUMB_LEN)?);
    tiff.get(from..from.checked_add(len)?).filter(|b| b.starts_with(&[0xFF, 0xD8]))
}

impl Exif {
    /// Read an EXIF block (the TIFF structure, without the "Exif" mark in front). Damaged parts are left out.
    pub fn parse(data: &[u8]) -> Exif {
        let mut e = Exif::default();
        let Some((t, dir)) = Tiff::open(data) else {
            return e;
        };
        e.orientation = t
            .find(dir, ORIENTATION)
            .filter(|at| t.u16(at + 2) == Some(3))
            .and_then(|at| t.u16(at + 8))
            .map_or(Orientation::Upright, Orientation::from_exif);
        e.make = t.text(dir, MAKE).unwrap_or_default();
        e.model = t.text(dir, MODEL).unwrap_or_default();
        e.taken =
            t.sub(dir, SUB_IFD).and_then(|d| t.text(d, DATE_TAKEN)).or_else(|| t.text(dir, DATE)).unwrap_or_default();
        e
    }

    /// The EXIF block of a JPEG file; the default when it has none.
    pub fn of_jpeg(data: &[u8]) -> Exif {
        block(data).map_or_else(Exif::default, Exif::parse)
    }

    /// Put camera and date into a JPEG file made by `jpeg_enc`. The orientation is written as upright: turn
    /// the pixels, not the tag. Without camera and date the file stays as it is.
    pub fn add_to_jpeg(&self, jpeg: &mut Vec<u8>) {
        let texts = [(MAKE, &self.make), (MODEL, &self.model), (DATE, &self.taken)];
        let texts: Vec<_> = texts.into_iter().filter(|(_, t)| !t.is_empty() && t.len() <= TEXT_MAX).collect();
        if texts.is_empty() || !jpeg.starts_with(&[0xFF, 0xD8]) {
            return;
        }
        // Big-endian TIFF: header, one directory sorted by tag, then the texts.
        let n = texts.len() + 1;
        let mut dir: Vec<u8> = b"MM\0\x2A\0\0\0\x08".to_vec();
        dir.extend_from_slice(&(n as u16).to_be_bytes());
        let mut heap: Vec<u8> = Vec::new();
        let heap_at = 8 + 2 + 12 * n + 4;
        let mut entry = |tag: u16, kind: u16, len: u32, value: [u8; 4]| {
            dir.extend_from_slice(&tag.to_be_bytes());
            dir.extend_from_slice(&kind.to_be_bytes());
            dir.extend_from_slice(&len.to_be_bytes());
            dir.extend_from_slice(&value);
        };
        let mut upright = false;
        for (tag, t) in texts {
            if tag > ORIENTATION && !upright {
                entry(ORIENTATION, 3, 1, [0, 1, 0, 0]);
                upright = true;
            }
            // Always at least four characters and a zero, so that the text never has to sit in the entry.
            let mut s = t.clone();
            s.resize(s.len().max(4) + 1, 0);
            entry(tag, 2, s.len() as u32, ((heap_at + heap.len()) as u32).to_be_bytes());
            heap.extend_from_slice(&s);
        }
        if !upright {
            entry(ORIENTATION, 3, 1, [0, 1, 0, 0]);
        }
        dir.extend_from_slice(&[0; 4]); // no further directory, so no small copy of the picture
        let mut seg = Vec::from([0xFF, 0xE1]);
        seg.extend_from_slice(&((2 + 6 + dir.len() + heap.len()) as u16).to_be_bytes());
        seg.extend_from_slice(b"Exif\0\0");
        seg.extend_from_slice(&dir);
        seg.extend_from_slice(&heap);
        // After the JFIF segment, which has to be the first one.
        let at = match jpeg.get(2..6) {
            Some(&[0xFF, 0xE0, l0, l1]) => (4 + usize::from(u16::from_be_bytes([l0, l1]))).min(jpeg.len()),
            _ => 2,
        };
        jpeg.splice(at..at, seg);
    }
}

impl Shot {
    /// Read an EXIF block, as [`Exif::parse`] does. Damaged parts are left out.
    pub fn parse(data: &[u8]) -> Shot {
        let mut s = Shot::default();
        let Some((t, dir)) = Tiff::open(data) else {
            return s;
        };
        s.position = t.sub(dir, GPS_IFD).and_then(|gps| t.position(gps)).unwrap_or_default();
        let Some(sub) = t.sub(dir, SUB_IFD) else {
            return s;
        };
        // A zero is how cameras say that they do not know.
        let fraction = |tag| t.fractions::<1>(sub, tag).map(|[f]| f).filter(|f| f.0 > 0);
        s.lens = t.text(sub, LENS_MODEL).unwrap_or_default();
        s.exposure = fraction(EXPOSURE).map(seconds).unwrap_or_default().into_bytes();
        s.aperture = fraction(F_NUMBER).map(|f| format!("f/{}", decimal(f))).unwrap_or_default().into_bytes();
        s.focal = fraction(FOCAL_LENGTH).map(|f| format!("{} mm", decimal(f))).unwrap_or_default().into_bytes();
        s.iso = t.number(sub, ISO).filter(|&n| n > 0).map(|n| format!("{n}")).unwrap_or_default().into_bytes();
        s
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    fn sample() -> Exif {
        Exif {
            orientation: Orientation::Upright,
            make: b"Sen".to_vec(),
            model: b"Cat 2000".to_vec(),
            taken: b"2026:12:24 10:00:00".to_vec(),
        }
    }

    #[test]
    fn what_is_written_is_read_back() {
        for jfif in [false, true] {
            let mut j = vec![0xFF, 0xD8];
            if jfif {
                j.extend_from_slice(&[0xFF, 0xE0, 0, 4, 1, 2]);
            }
            j.extend_from_slice(&[0xFF, 0xDA, 0, 2]);
            sample().add_to_jpeg(&mut j);
            assert_eq!(Exif::of_jpeg(&j), sample());
            assert_eq!(&j[..4], if jfif { &[0xFF, 0xD8, 0xFF, 0xE0] } else { &[0xFF, 0xD8, 0xFF, 0xE1] });
        }
    }

    #[test]
    fn nothing_known_adds_nothing() {
        let mut j = vec![0xFF, 0xD8, 0xFF, 0xD9];
        Exif::default().add_to_jpeg(&mut j);
        assert_eq!(j.len(), 4);
    }

    #[test]
    fn little_endian_orientation() {
        let mut t = b"II\x2A\0\x08\0\0\0\x01\0".to_vec();
        t.extend_from_slice(&[0x12, 0x01, 3, 0, 1, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 0]);
        assert_eq!(Exif::parse(&t).orientation, Orientation::RotateRight);
        for n in 0..t.len() {
            Exif::parse(&t[..n]);
        }
        t[4] = 0xFF;
        assert_eq!(Exif::parse(&t).orientation, Orientation::Upright);
    }

    #[test]
    fn damaged_blocks_return() {
        let mut j = vec![0xFF, 0xD8, 0xFF, 0xDA, 0, 2];
        sample().add_to_jpeg(&mut j);
        for i in 0..j.len() {
            for v in [0, 1, 0x7F, 0x80, 0xFF] {
                let mut d = j.clone();
                d[i] = v;
                Exif::of_jpeg(&d);
            }
        }
    }

    /// One entry of a test block: tag, kind, count and the bytes of the value.
    type Entry = (u16, u16, u32, Vec<u8>);

    /// A block with a first directory that points to an Exif and a GPS directory.
    fn block_with(big: bool, sub: &[Entry], gps: &[Entry]) -> Vec<u8> {
        let b16 = |v: u16| {
            if big {
                v.to_be_bytes()
            } else {
                v.to_le_bytes()
            }
        };
        let b32 = |v: u32| {
            if big {
                v.to_be_bytes()
            } else {
                v.to_le_bytes()
            }
        };
        let size = |d: &[Entry]| 2 + 12 * d.len() + 4;
        let (sub_at, gps_at) = (8 + 2 + 12 * 2 + 4, 8 + 2 + 12 * 2 + 4 + size(sub));
        let mut out = if big { b"MM".to_vec() } else { b"II".to_vec() };
        out.extend_from_slice(&b16(42));
        out.extend_from_slice(&b32(8));
        let first = [(SUB_IFD, LONG, 1, b32(sub_at as u32).to_vec()), (GPS_IFD, LONG, 1, b32(gps_at as u32).to_vec())];
        let mut heap = Vec::new();
        let heap_at = gps_at + size(gps);
        for dir in [&first[..], sub, gps] {
            out.extend_from_slice(&b16(dir.len() as u16));
            for (tag, kind, count, value) in dir {
                out.extend_from_slice(&b16(*tag));
                out.extend_from_slice(&b16(*kind));
                out.extend_from_slice(&b32(*count));
                if value.len() <= 4 {
                    let mut v = value.clone();
                    v.resize(4, 0);
                    out.extend_from_slice(&v);
                } else {
                    out.extend_from_slice(&b32((heap_at + heap.len()) as u32));
                    heap.extend_from_slice(value);
                }
            }
            out.extend_from_slice(&[0; 4]);
        }
        out.extend_from_slice(&heap);
        out
    }

    fn rationals(big: bool, tag: u16, values: &[(u32, u32)]) -> Entry {
        let mut v = Vec::new();
        for &(n, d) in values {
            for x in [n, d] {
                v.extend_from_slice(&if big { x.to_be_bytes() } else { x.to_le_bytes() });
            }
        }
        (tag, RATIONAL, values.len() as u32, v)
    }

    fn text(tag: u16, s: &[u8]) -> Entry {
        (tag, ASCII, s.len() as u32 + 1, [s, b"\0"].concat())
    }

    fn gps(big: bool, ns: &[u8], lat: [(u32, u32); 3], ew: &[u8], lon: [(u32, u32); 3]) -> Vec<Entry> {
        vec![
            text(LATITUDE_REF, ns),
            rationals(big, LATITUDE, &lat),
            text(LONGITUDE_REF, ew),
            rationals(big, LONGITUDE, &lon),
        ]
    }

    const SAIGON_LAT: [(u32, u32); 3] = [(10, 1), (46, 1), (3684, 100)];
    const SAIGON_LON: [(u32, u32); 3] = [(106, 1), (42, 1), (324, 100)];

    fn full(big: bool) -> Vec<u8> {
        let iso = if big { 400u16.to_be_bytes() } else { 400u16.to_le_bytes() };
        let sub = [
            rationals(big, EXPOSURE, &[(10, 1250)]),
            rationals(big, F_NUMBER, &[(28, 10)]),
            (ISO, SHORT, 1, iso.to_vec()),
            rationals(big, FOCAL_LENGTH, &[(425, 100)]),
            text(LENS_MODEL, b"Cat 35mm F2.8"),
        ];
        block_with(big, &sub, &gps(big, b"N", SAIGON_LAT, b"E", SAIGON_LON))
    }

    #[test]
    fn how_and_where_a_photo_was_taken() {
        for big in [false, true] {
            let s = Shot::parse(&full(big));
            assert_eq!(s.lens, b"Cat 35mm F2.8");
            assert_eq!(s.exposure, b"1/125 s");
            assert_eq!(s.aperture, b"f/2.8");
            assert_eq!(s.iso, b"400");
            assert_eq!(s.focal, b"4.3 mm");
            assert_eq!(s.position, b"10.7769, 106.7009");
        }
        let south = block_with(false, &[], &gps(false, b"S", SAIGON_LAT, b"W", [(180, 1), (0, 1), (0, 1)]));
        assert_eq!(Shot::parse(&south).position, b"-10.7769, -180.0000");
        for (time, shown) in [((1, 4), "1/4 s"), ((3, 10), "0.3 s"), ((1, 1), "1 s"), ((25, 10), "2.5 s")] {
            let b = block_with(false, &[rationals(false, EXPOSURE, &[time])], &[]);
            assert_eq!(Shot::parse(&b).exposure, shown.as_bytes());
        }
    }

    #[test]
    fn nonsense_values_are_left_out() {
        let ok = [(1, 1), (0, 1), (0, 1)];
        let bad = [
            gps(false, b"X", ok, b"E", ok),
            gps(false, b"N", ok, b"N", ok),
            gps(false, b"N", [(1, 0), (0, 1), (0, 1)], b"E", ok),
            gps(false, b"N", [(0, 0); 3], b"E", [(0, 0); 3]),
            gps(false, b"N", [(90, 1), (1, 1), (0, 1)], b"E", ok),
            gps(false, b"N", ok, b"E", [(181, 1), (0, 1), (0, 1)]),
            gps(false, b"N", [(u32::MAX, 1); 3], b"E", ok),
            gps(false, b"N", ok, b"E", ok)[..3].to_vec(),
        ];
        for g in bad {
            assert_eq!(Shot::parse(&block_with(false, &[], &g)).position, b"");
        }
        let sub = [
            rationals(false, EXPOSURE, &[(0, 1)]),
            rationals(false, F_NUMBER, &[(28, 0)]),
            (ISO, ASCII, 4, b"400\0".to_vec()),
            (FOCAL_LENGTH, RATIONAL, 0, vec![0; 8]),
            (LENS_MODEL, ASCII, u32::MAX, vec![b'a'; 8]),
        ];
        assert_eq!(Shot::parse(&block_with(false, &sub, &[])), Shot::default());
        // The longest numbers stay numbers, and a long name is cut.
        let sub = [rationals(false, EXPOSURE, &[(u32::MAX, 1)]), text(LENS_MODEL, &[b'a'; 500])];
        let s = Shot::parse(&block_with(false, &sub, &[]));
        assert_eq!(s.exposure, b"4294967295 s");
        assert_eq!(s.lens.len(), TEXT_MAX);
    }

    #[test]
    fn cut_and_damaged_shot_blocks_return() {
        for big in [false, true] {
            let b = full(big);
            for n in 0..b.len() {
                Shot::parse(&b[..n]);
                Exif::parse(&b[..n]);
            }
            for i in 0..b.len() {
                for v in [0, 1, 2, 5, 0x7F, 0x80, 0xFF] {
                    let mut d = b.clone();
                    d[i] = v;
                    let s = Shot::parse(&d);
                    let longest = [&s.lens, &s.exposure, &s.aperture, &s.iso, &s.focal, &s.position];
                    assert!(longest.iter().all(|t| t.len() <= TEXT_MAX));
                    Exif::parse(&d);
                }
            }
        }
    }

    #[test]
    fn an_edited_photo_keeps_no_position() {
        let e = Exif::parse(&full(true));
        let mut j = vec![0xFF, 0xD8, 0xFF, 0xDA, 0, 2];
        Exif { model: b"Cat".to_vec(), ..e }.add_to_jpeg(&mut j);
        assert_eq!(Shot::parse(block_of(&j).unwrap()), Shot::default());
    }

    #[test]
    fn the_block_of_a_png_file() {
        let chunk = |kind: &[u8], body: &[u8]| [&(body.len() as u32).to_be_bytes()[..], kind, body, &[0; 4]].concat();
        let png = [b"\x89PNG\r\n\x1a\n".to_vec(), chunk(b"IHDR", &[0; 13]), chunk(b"eXIf", &full(false))].concat();
        assert_eq!(block_of(&png), Some(&full(false)[..]));
        for n in 0..png.len() {
            block_of(&png[..n]);
        }
        let mut huge = png.clone();
        huge[8..12].copy_from_slice(&[0xFF; 4]);
        assert_eq!(block_of(&huge), None);
    }
}
