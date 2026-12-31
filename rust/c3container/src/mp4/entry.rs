//! What a track is: the sample description ("stsd") with its codec boxes, for both ISO files and the older
//! QuickTime layout, and the track header with size, rotation and language.

use super::boxes::{boxes, find, find_path, FourCc};
use crate::media::{flac_streaminfo, AudioInfo, Codec, Kind, PcmFormat, Track, VideoInfo};
use crate::source::{be16, be32, be64};
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use core::ops::Range;

/// Describe the track in `trak`. `None` for tracks that hold no sound, picture or subtitle (timecode, hints).
pub fn track(buf: &[u8], trak: Range<usize>) -> Option<Track> {
    let mdia = find(buf, trak.clone(), b"mdia")?;
    let handler: FourCc = {
        let hdlr = find(buf, mdia.clone(), b"hdlr")?;
        buf[hdlr].get(8..12)?.try_into().ok()?
    };
    let stsd = find_path(buf, mdia.clone(), &[b"minf", b"stbl", b"stsd"])?;
    // version 0 of the box with a sound version of 1 or 2 is the QuickTime layout
    let quicktime = buf.get(stsd.start) == Some(&0);
    let entry = boxes(buf, stsd.start.checked_add(8)?..stsd.end).next()?;
    let tkhd = Header::new(buf, find(buf, trak.clone(), b"tkhd")?)?;
    let mut t = Track {
        id: u64::from(tkhd.id),
        kind: Kind::Subtitle,
        codec: Codec::Unknown,
        config: Vec::new(),
        language: language(buf, mdia.clone()),
        name: name(buf, trak),
        default: tkhd.enabled,
        encrypted: false,
        preroll: 0,
    };
    let mut format = entry.kind;
    if matches!(&format, b"encv" | b"enca" | b"enct" | b"encs") {
        t.encrypted = true;
        format = *b"enc?";
    }
    match &handler {
        b"vide" => video(buf, entry.body, &format, &tkhd, &mut t)?,
        b"soun" => audio(buf, entry.body, &format, quicktime, &mut t)?,
        b"text" | b"sbtl" | b"subt" => {
            t.codec = match &format {
                b"tx3g" | b"text" => Codec::MovText,
                _ => Codec::Unknown,
            }
        }
        _ => return None,
    }
    Some(t)
}

/// The fields of "tkhd" that matter.
struct Header {
    enabled: bool,
    id: u32,
    width: u32,
    height: u32,
    rotation: u16,
}

impl Header {
    fn new(buf: &[u8], body: Range<usize>) -> Option<Header> {
        let b = &buf[body];
        let wide = *b.first()? == 1;
        let id = be32(b, if wide { 20 } else { 12 })?;
        let matrix = if wide { 52 } else { 40 };
        let m = |i: usize| be32(b, matrix + i * 4).map(|v| v as i32);
        // [a b u, c d v, x y w]: a turn has a = d = 0, a half turn has a and d negative
        let (a, c) = (m(0)?, m(3)?);
        let rotation = match (a.signum(), m(1)?.signum(), c.signum(), m(4)?.signum()) {
            (0, 1, -1, 0) => 90,
            (-1, 0, 0, -1) => 180,
            (0, -1, 1, 0) => 270,
            _ => 0,
        };
        let size = |at| be32(b, at).map(|v| v >> 16);
        Some(Header {
            enabled: b.get(3)? & 1 != 0,
            id,
            width: size(matrix + 36)?,
            height: size(matrix + 40)?,
            rotation,
        })
    }
}

fn video(buf: &[u8], body: Range<usize>, format: &FourCc, tkhd: &Header, t: &mut Track) -> Option<()> {
    let width = u32::from(be16(&buf[..body.end], body.start + 24)?);
    let height = u32::from(be16(&buf[..body.end], body.start + 26)?);
    let inner = (body.start + 78).min(body.end)..body.end;
    let get = |kind| find(buf, inner.clone(), kind).map(|r| buf[r].to_vec()).unwrap_or_default();
    (t.codec, t.config) = match format {
        b"avc1" | b"avc3" => (Codec::H264, get(b"avcC")),
        b"hvc1" | b"hev1" => (Codec::H265, get(b"hvcC")),
        b"av01" => (Codec::Av1, get(b"av1C")),
        b"vp09" => (Codec::Vp9, Vec::new()),
        b"vp08" => (Codec::Vp8, Vec::new()),
        _ => (Codec::Unknown, Vec::new()),
    };
    let (mut display_width, mut display_height) = (width, height);
    if let Some(pasp) = find(buf, inner, b"pasp") {
        let (h, v) = (be32(&buf[pasp.clone()], 0)?, be32(&buf[pasp], 4)?);
        if h != 0 && v != 0 {
            display_width = u32::try_from(u64::from(width) * u64::from(h) / u64::from(v)).unwrap_or(width);
        }
    } else if tkhd.width != 0 && tkhd.height != 0 {
        (display_width, display_height) = (tkhd.width, tkhd.height);
    }
    t.kind = Kind::Video(VideoInfo { width, height, display_width, display_height, rotation: tkhd.rotation });
    Some(())
}

fn audio(buf: &[u8], body: Range<usize>, format: &FourCc, quicktime: bool, t: &mut Track) -> Option<()> {
    let b = &buf[body.clone()];
    let version = if quicktime { be16(b, 8)? } else { 0 };
    let mut channels = be16(b, 16)?;
    let mut bits = be16(b, 18)?;
    let mut rate = be32(b, 24)? >> 16;
    let mut lpcm_flags = 0;
    let header = match version {
        1 => 44,
        2 => {
            rate = f64::from_bits(be64(b, 32)?) as u32;
            channels = be32(b, 40)?.try_into().ok()?;
            bits = be32(b, 48)?.try_into().ok()?;
            lpcm_flags = be32(b, 52)?;
            64
        }
        _ => 28,
    };
    let mut inner = (body.start + header).min(body.end)..body.end;
    if let Some(wave) = find(buf, inner.clone(), b"wave") {
        inner = wave; // QuickTime puts the codec boxes one level down
    }
    let get = |kind| find(buf, inner.clone(), kind).map(|r| &buf[r]);
    let little = get(b"enda").is_some_and(|b| b.ends_with(&[1]));
    let pcm = |bits, float, big_endian| Codec::Pcm(PcmFormat { bits, float, big_endian, signed: true });
    (t.codec, t.config) = match format {
        b"mp4a" => get(b"esds").and_then(esds).unwrap_or((Codec::Aac, Vec::new())),
        b".mp3" | b"ms\0U" => (Codec::Mp3, Vec::new()),
        b"Opus" => (Codec::Opus, get(b"dOps").and_then(opus_head).unwrap_or_default()),
        b"fLaC" => (Codec::Flac, get(b"dfLa").and_then(|b| b.get(4..)).map(flac_streaminfo).unwrap_or_default()),
        b"ac-3" => (Codec::Ac3, Vec::new()),
        b"ec-3" => (Codec::Eac3, Vec::new()),
        b"dtsc" | b"dtsh" | b"dtsl" | b"dtse" => (Codec::Dts, Vec::new()),
        b"sowt" => (pcm(bits as u8, false, false), Vec::new()),
        b"twos" => (pcm(bits as u8, false, true), Vec::new()),
        b"in24" => (pcm(24, false, !little), Vec::new()),
        b"in32" => (pcm(32, false, !little), Vec::new()),
        b"fl32" => (pcm(32, true, !little), Vec::new()),
        b"fl64" => (pcm(64, true, !little), Vec::new()),
        b"raw " => (Codec::Pcm(PcmFormat { bits: 8, float: false, big_endian: false, signed: false }), Vec::new()),
        b"lpcm" => {
            let f = PcmFormat {
                bits: bits as u8,
                float: lpcm_flags & 1 != 0,
                big_endian: lpcm_flags & 2 != 0,
                signed: lpcm_flags & 5 != 0,
            };
            (Codec::Pcm(f), Vec::new())
        }
        b"ipcm" | b"fpcm" => match get(b"pcmC") {
            Some([_, _, _, _, flags, bits, ..]) => (pcm(*bits, format == b"fpcm", flags & 1 == 0), Vec::new()),
            _ => (Codec::Unknown, Vec::new()),
        },
        _ => (Codec::Unknown, Vec::new()),
    };
    if let Codec::Pcm(f) = t.codec {
        if !matches!(f.bits, 8 | 16 | 24 | 32 | 64) || channels == 0 {
            t.codec = Codec::Unknown;
        }
    }
    if t.codec == Codec::Opus {
        t.preroll = 80_000;
    }
    t.kind = Kind::Audio(AudioInfo { rate, channels });
    Some(())
}

/// The object type and decoder set-up bytes from an "esds" box: nested descriptors, each a tag byte, a length in
/// 7-bit groups, and a body.
fn esds(b: &[u8]) -> Option<(Codec, Vec<u8>)> {
    let es = descriptor(b.get(4..)?, 3)?;
    let flags = *es.get(2)?;
    let mut at = 3;
    if flags & 0x80 != 0 {
        at += 2;
    }
    if flags & 0x40 != 0 {
        at += 1 + usize::from(*es.get(at)?);
    }
    if flags & 0x20 != 0 {
        at += 2;
    }
    let config = descriptor(es.get(at..)?, 4)?;
    let codec = match config.first()? {
        0x40 | 0x66..=0x68 => Codec::Aac,
        0x69 | 0x6B => Codec::Mp3,
        0xA5 => Codec::Ac3,
        0xA6 => Codec::Eac3,
        0xA9..=0xAC => Codec::Dts,
        _ => Codec::Unknown,
    };
    let specific = config.get(13..).and_then(|b| descriptor(b, 5)).unwrap_or_default();
    Some((codec, specific.to_vec()))
}

/// The body of the first descriptor in `b` when its tag is `tag`.
fn descriptor(b: &[u8], tag: u8) -> Option<&[u8]> {
    if *b.first()? != tag {
        return None;
    }
    let mut len = 0usize;
    for i in 1..=4 {
        let v = *b.get(i)?;
        len = len << 7 | usize::from(v & 0x7F);
        if v & 0x80 == 0 {
            let body = &b[i + 1..];
            return Some(&body[..len.min(body.len())]);
        }
    }
    None
}

/// Turn "dOps" (big-endian, version 0) into the OpusHead packet that Ogg and Matroska carry.
fn opus_head(b: &[u8]) -> Option<Vec<u8>> {
    let mut h = b"OpusHead\x01".to_vec();
    h.push(*b.get(1)?);
    h.extend_from_slice(&be16(b, 2)?.to_le_bytes());
    h.extend_from_slice(&be32(b, 4)?.to_le_bytes());
    h.extend_from_slice(&be16(b, 8)?.to_le_bytes());
    h.extend_from_slice(b.get(10..)?);
    Some(h)
}

/// "elng" when present, else the three packed letters of "mdhd".
fn language(buf: &[u8], mdia: Range<usize>) -> String {
    if let Some(elng) = find(buf, mdia.clone(), b"elng") {
        return text(buf[elng].get(4..).unwrap_or_default());
    }
    let Some(mdhd) = find(buf, mdia, b"mdhd") else { return String::new() };
    let b = &buf[mdhd];
    let at = if b.first() == Some(&1) { 32 } else { 20 };
    let packed = be16(b, at).unwrap_or(0);
    // values below 0x400 are old Macintosh language numbers; "und" means undetermined
    if packed < 0x400 || packed == 0x55C4 {
        return String::new();
    }
    [10, 5, 0].iter().map(|s| char::from((packed >> s & 0x1F) as u8 + 0x60)).collect()
}

fn name(buf: &[u8], trak: Range<usize>) -> String {
    find_path(buf, trak, &[b"udta", b"name"]).map(|r| text(&buf[r])).unwrap_or_default()
}

/// Text up to the first zero byte, with bad UTF-8 replaced.
fn text(b: &[u8]) -> String {
    let end = b.iter().position(|&c| c == 0).unwrap_or(b.len());
    String::from_utf8_lossy(&b[..end]).trim().to_string()
}
