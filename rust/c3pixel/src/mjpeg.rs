//! Webcam MJPEG frames as JPEG files. A camera's MJPEG frame is one baseline JPEG image, but many cameras
//! leave out the Huffman tables (DHT segments) and expect the receiver to use the standard ones, and some pad
//! the frame after the end marker. Such a frame is not a valid file for other programs.
//!
//! This module checks a frame's structure and, when the tables are missing, inserts the standard tables in
//! front of the scan. The picture data is copied, never decoded or re-encoded, so a photo taken from an MJPEG
//! stream keeps exactly the camera's quality.

use crate::jpeg_tables;
use alloc::borrow::Cow;
use alloc::vec::Vec;

/// Why a frame is not a usable JPEG image.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// Shorter than the smallest possible image.
    TooShort,
    /// Does not begin with the start-of-image marker.
    NoStart,
    /// A marker segment is malformed or runs past the end of the data.
    BadSegment,
    /// No frame header (size of the picture) before the scan.
    NoFrameHeader,
    /// The picture's width or height is zero.
    ZeroSize,
    /// No scan: the headers end without picture data.
    NoScan,
    /// No end-of-image marker after the scan: the frame was cut short.
    NoEnd,
}

/// What `inspect` found.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Info {
    pub width: u16,
    pub height: u16,
    /// False when the frame relies on the standard Huffman tables.
    pub has_huffman_tables: bool,
    /// Bytes from the start up to and including the end-of-image marker; anything after is padding.
    pub len: usize,
    /// Offset of the start-of-scan marker, where missing tables are inserted.
    scan: usize,
}

const SOI: u8 = 0xD8;
const EOI: u8 = 0xD9;
const SOS: u8 = 0xDA;
const DHT: u8 = 0xC4;

/// Check the structure of a frame: start marker, well-formed header segments, a frame header with a size, a
/// scan, and an end marker. The compressed picture data itself is not examined.
pub fn inspect(data: &[u8]) -> Result<Info, Error> {
    if data.len() < 4 {
        return Err(Error::TooShort);
    }
    if data[..2] != [0xFF, SOI] {
        return Err(Error::NoStart);
    }
    let mut size = None;
    let mut has_huffman_tables = false;
    let mut i = 2;
    let scan = loop {
        if data.get(i) != Some(&0xFF) {
            return Err(if i >= data.len() { Error::NoScan } else { Error::BadSegment });
        }
        // Any number of 0xFF fill bytes may precede a marker.
        while data.get(i + 1) == Some(&0xFF) {
            i += 1;
        }
        let marker = *data.get(i + 1).ok_or(Error::NoScan)?;
        match marker {
            SOS => break i,
            EOI => return Err(Error::NoScan),
            // Markers without a length have no business before the scan.
            0x00 | 0x01 | 0xD0..=0xD8 => return Err(Error::BadSegment),
            _ => {}
        }
        let len = match (data.get(i + 2), data.get(i + 3)) {
            (Some(&hi), Some(&lo)) => usize::from(hi) << 8 | usize::from(lo),
            _ => return Err(Error::BadSegment),
        };
        let body = data.get(i + 4..i + 2 + len).ok_or(Error::BadSegment)?;
        if len < 2 {
            return Err(Error::BadSegment);
        }
        match marker {
            DHT => has_huffman_tables = true,
            // Frame headers of every coding process: precision, height, width, ...
            0xC0..=0xC3 | 0xC5..=0xC7 | 0xC9..=0xCB | 0xCD..=0xCF => {
                if body.len() < 6 {
                    return Err(Error::BadSegment);
                }
                size = Some((u16::from(body[3]) << 8 | u16::from(body[4]), u16::from(body[1]) << 8 | u16::from(body[2])));
            }
            _ => {}
        }
        i += 2 + len;
    };
    let (width, height) = size.ok_or(Error::NoFrameHeader)?;
    if width == 0 || height == 0 {
        return Err(Error::ZeroSize);
    }
    // The last end marker after the scan. Inside the picture data 0xFF is always followed by 0x00 or a
    // restart marker, so 0xFF 0xD9 there can only be the end.
    let end = data[scan..].windows(2).rposition(|w| w == [0xFF, EOI]).ok_or(Error::NoEnd)?;
    Ok(Info { width, height, has_huffman_tables, len: scan + end + 2, scan })
}

/// The frame as a JPEG file any program can open: padding after the end marker is dropped, and when the frame
/// has no Huffman tables the standard ones are inserted (420 bytes). A frame that needs no change is returned
/// borrowed, without copying.
pub fn to_jpeg(data: &[u8]) -> Result<Cow<'_, [u8]>, Error> {
    let info = inspect(data)?;
    if info.has_huffman_tables {
        return Ok(Cow::Borrowed(&data[..info.len]));
    }
    let mut out = Vec::with_capacity(info.len + 420);
    out.extend_from_slice(&data[..info.scan]);
    jpeg_tables::push_dht(&mut out);
    out.extend_from_slice(&data[info.scan..info.len]);
    Ok(Cow::Owned(out))
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use crate::frame::Frame;
    use crate::jpeg_enc::{encode, Source, Subsampling};
    use alloc::vec;

    /// A complete JPEG file from the encoder, 16 x 8.
    pub(crate) fn sample() -> Vec<u8> {
        let px: Vec<u32> = (0..128u32).map(|i| i * 0x0002_0304).collect();
        encode(&Source::Xrgb(Frame::new(&px, 16, 8, 16).unwrap()), 85, Subsampling::S422).unwrap()
    }

    /// The same file as a webcam would send it: the DHT segment removed.
    pub(crate) fn without_tables(jpeg: &[u8]) -> Vec<u8> {
        let at = jpeg.windows(2).position(|w| w == [0xFF, DHT]).unwrap();
        let len = usize::from(jpeg[at + 2]) << 8 | usize::from(jpeg[at + 3]);
        let mut v = jpeg[..at].to_vec();
        v.extend_from_slice(&jpeg[at + 2 + len..]);
        v
    }

    #[test]
    fn a_complete_file_is_returned_as_it_is() {
        let j = sample();
        let info = inspect(&j).unwrap();
        assert_eq!((info.width, info.height, info.has_huffman_tables, info.len), (16, 8, true, j.len()));
        assert!(matches!(to_jpeg(&j).unwrap(), Cow::Borrowed(b) if b == &j[..]));
    }

    #[test]
    fn missing_tables_are_inserted_and_nothing_else_changes() {
        let j = sample();
        let bare = without_tables(&j);
        assert_eq!(bare.len(), j.len() - 420);
        assert!(!inspect(&bare).unwrap().has_huffman_tables);
        let fixed = to_jpeg(&bare).unwrap();
        // The encoder writes its tables right before the scan too, so the repaired file equals the original.
        assert_eq!(&fixed[..], &j[..]);
        assert!(matches!(to_jpeg(&fixed).unwrap(), Cow::Borrowed(_)), "repairing twice changes nothing");
    }

    #[test]
    fn padding_after_the_end_marker_is_dropped() {
        let j = sample();
        let mut padded = without_tables(&j);
        padded.extend_from_slice(&[0, 0, 0xFF, 0, 0]);
        assert_eq!(&to_jpeg(&padded).unwrap()[..], &j[..]);
        let mut full = j.clone();
        full.extend_from_slice(&[0; 9]);
        assert_eq!(&to_jpeg(&full).unwrap()[..], &j[..]);
    }

    #[test]
    fn fill_bytes_before_a_marker_are_accepted() {
        let j = sample();
        let mut v = vec![0xFF, 0xD8, 0xFF, 0xFF];
        v.extend_from_slice(&j[2..]);
        assert_eq!(inspect(&v).unwrap().len, v.len());
    }

    #[test]
    fn broken_frames_are_errors() {
        let j = sample();
        assert_eq!(inspect(&[]), Err(Error::TooShort));
        assert_eq!(inspect(&[0xFF, 0xD8, 0xFF]), Err(Error::TooShort));
        assert_eq!(inspect(&[0x89, b'P', b'N', b'G', 0]), Err(Error::NoStart));
        assert_eq!(inspect(&[0xFF, 0xD8, 0xFF, 0xD9]), Err(Error::NoScan));
        assert_eq!(inspect(&[0xFF, 0xD8, 0x00, 0x00]), Err(Error::BadSegment));
        assert_eq!(inspect(&[0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x01]), Err(Error::BadSegment));
        assert_eq!(inspect(&[0xFF, 0xD8, 0xFF, 0xE0, 0xFF, 0xFF, 0]), Err(Error::BadSegment));
        assert_eq!(inspect(&[0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x02]), Err(Error::NoScan));
        assert_eq!(inspect(&[0xFF, 0xD8, 0xFF, 0xD0, 0x00, 0x02]), Err(Error::BadSegment));
        assert_eq!(inspect(&j[..j.len() - 2]), Err(Error::NoEnd), "cut before the end marker");
        // Every truncation is an error and none panics.
        for n in 0..j.len() {
            assert!(inspect(&j[..n]).is_err(), "prefix of {n} bytes");
        }
        // Without the frame header.
        let sof = j.windows(2).position(|w| w == [0xFF, 0xC0]).unwrap();
        let mut v = j[..sof].to_vec();
        v.extend_from_slice(&j[sof + 19..]);
        assert_eq!(inspect(&v), Err(Error::NoFrameHeader));
        // With a zero height.
        let mut z = j.clone();
        z[sof + 5] = 0;
        z[sof + 6] = 0;
        assert_eq!(inspect(&z), Err(Error::ZeroSize));
    }

    #[test]
    fn random_bytes_never_panic() {
        let mut x = 0x2545_F491u32;
        let mut buf = vec![0u8; 300];
        for round in 0..2000 {
            for b in buf.iter_mut() {
                x ^= x << 13;
                x ^= x >> 17;
                x ^= x << 5;
                *b = if x % 5 == 0 { 0xFF } else { (x >> 8) as u8 };
            }
            buf[0] = 0xFF;
            buf[1] = 0xD8;
            let _ = to_jpeg(&buf[..round % 300]);
        }
    }
}
