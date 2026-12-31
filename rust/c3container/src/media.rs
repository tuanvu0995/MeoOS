//! The types both container formats share. Decoder set-up data is brought into one form per codec here, so that a
//! decoder never needs to know which container a packet came from.

use alloc::string::String;
use alloc::vec::Vec;

/// What a track's packets are encoded with. `Track::config` holds what the decoder needs to start:
///
/// | Codec | `config` |
/// |---|---|
/// | `H264`, `H265`, `Av1` | the avcC, hvcC or av1C record |
/// | `Aac` | the AudioSpecificConfig |
/// | `Opus` | an OpusHead packet |
/// | `Vorbis` | the three header packets, Xiph-laced as in Matroska |
/// | `Flac` | the 34-byte STREAMINFO block |
/// | `Ass` | the script header |
/// | others | empty, or bytes the decoder can ignore |
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Codec {
    Vp8,
    Vp9,
    Av1,
    H264,
    H265,
    Aac,
    Mp3,
    Opus,
    Vorbis,
    Flac,
    Pcm(PcmFormat),
    Ac3,
    Eac3,
    Dts,
    /// Plain text with SubRip tags.
    SubRip,
    WebVtt,
    /// SubStation Alpha, versions 4 and 4+.
    Ass,
    /// 3GPP timed text in MP4 ("tx3g").
    MovText,
    /// Anything else. The track is listed so that an app can say it exists.
    Unknown,
}

/// Layout of uncompressed sound samples.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PcmFormat {
    pub bits: u8,
    pub float: bool,
    pub big_endian: bool,
    pub signed: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct VideoInfo {
    /// Size of the coded picture in pixels, as the container states it.
    pub width: u32,
    pub height: u32,
    /// Size to show it at, before `rotation`. Differs from the coded size for non-square pixels.
    pub display_width: u32,
    pub display_height: u32,
    /// Clockwise turn to apply when showing the picture: 0, 90, 180 or 270 degrees.
    pub rotation: u16,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AudioInfo {
    /// Samples per second and channels, as the container states them; the decoder has the last word.
    pub rate: u32,
    pub channels: u16,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind {
    Video(VideoInfo),
    Audio(AudioInfo),
    Subtitle,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Track {
    /// The number the file gives the track.
    pub id: u64,
    pub kind: Kind,
    pub codec: Codec,
    pub config: Vec<u8>,
    /// Language code as the file writes it ("eng", "vie", "en-US"); empty when not stated.
    pub language: String,
    /// Name given by the author; often empty.
    pub name: String,
    /// The author marked the track as the one to choose.
    pub default: bool,
    /// Copy protected. Such a track cannot be enabled.
    pub encrypted: bool,
    /// Sound to decode and throw away before a seek target, in microseconds (Opus needs 80 ms).
    pub preroll: i64,
}

/// One encoded frame, one or more sound frames, or one subtitle.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Packet {
    /// Index into `Reader::tracks`.
    pub track: usize,
    /// When to present it, in microseconds. Negative for sound that only primes the decoder.
    pub time: i64,
    /// In microseconds; 0 when the file does not say.
    pub duration: i64,
    /// Decoding can start here.
    pub key: bool,
    /// Sound to drop from the end of the decoded packet, in microseconds.
    pub trim_end: i64,
    pub data: Vec<u8>,
}

/// `value` units of 1/`scale` second in microseconds, rounded down.
pub(crate) fn to_micros(value: i64, scale: u32) -> i64 {
    let v = i128::from(value) * 1_000_000;
    v.div_euclid(i128::from(scale.max(1))).clamp(i128::from(i64::MIN), i128::from(i64::MAX)) as i64
}

/// Microseconds in units of 1/`scale` second: the last unit that `to_micros` puts at or before `micros`, so that
/// going there and back does not land one sample early.
pub(crate) fn from_micros(micros: i64, scale: u32) -> i64 {
    let v = (i128::from(micros) + 1) * i128::from(scale) - 1;
    v.div_euclid(1_000_000).clamp(i128::from(i64::MIN), i128::from(i64::MAX)) as i64
}

/// Bytes of the STREAMINFO block out of a run of FLAC metadata blocks, or empty.
pub(crate) fn flac_streaminfo(blocks: &[u8]) -> Vec<u8> {
    // block header: 1 bit last, 7 bits type (0 = STREAMINFO), 24 bits length
    match blocks {
        [t, 0, 0, 34, rest @ ..] if t & 0x7F == 0 && rest.len() >= 34 => rest[..34].to_vec(),
        _ => Vec::new(),
    }
}
