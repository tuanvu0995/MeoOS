//! Track descriptions ("TrackEntry").

use super::ebml::{float, id, int, text, uint, Elements};
use crate::media::{flac_streaminfo, AudioInfo, Codec, Kind, PcmFormat, Track, VideoInfo};
use alloc::string::{String, ToString};
use alloc::vec::Vec;

/// A track and what is needed to read its blocks.
pub struct Entry {
    pub track: Track,
    /// Subtracted from the timestamps, in nanoseconds.
    pub delay: i64,
    /// Duration of one frame in nanoseconds, or 0.
    pub frame_duration: i64,
    /// Bytes to put back in front of every frame ("header stripping").
    pub prefix: Vec<u8>,
    /// Lines to drop from the start of every frame: the older WebVTT mapping puts a name and settings there.
    pub skip_lines: usize,
}

/// Codec names of the older WebVTT mapping: "D_WEBVTT/SUBTITLES" and "D_WEBVTT/CAPTIONS".
const OLD_WEBVTT: &str = "D_WEBVTT/";
/// Longest `Entry::prefix` accepted.
const MAX_PREFIX: usize = 256;

fn nanos(b: &[u8]) -> i64 {
    i64::try_from(uint(b)).unwrap_or(0)
}

/// Read one track. `None` for kinds that are not sound, picture or subtitle, and for a track without a number.
pub fn entry(b: &[u8]) -> Option<Entry> {
    let (mut number, mut kind, mut codec_id) = (0, 0, String::new());
    let (mut private, mut video, mut audio, mut encodings): (&[u8], &[u8], &[u8], &[u8]) = (&[], &[], &[], &[]);
    let (mut language, mut language_new, mut name) = ("eng".to_string(), None, String::new());
    let (mut default, mut delay, mut frame_duration, mut preroll) = (true, 0, 0, 0);
    for (what, b) in Elements(b) {
        match what {
            id::TRACK_NUMBER => number = uint(b),
            id::TRACK_TYPE => kind = uint(b),
            id::CODEC_ID => codec_id = text(b),
            id::CODEC_PRIVATE => private = b,
            id::CODEC_DELAY => delay = nanos(b),
            id::SEEK_PRE_ROLL => preroll = nanos(b),
            id::DEFAULT_DURATION => frame_duration = nanos(b),
            id::FLAG_DEFAULT => default = uint(b) != 0,
            id::LANGUAGE => language = text(b),
            id::LANGUAGE_BCP47 => language_new = Some(text(b)),
            id::NAME => name = text(b),
            id::VIDEO => video = b,
            id::AUDIO => audio = b,
            id::CONTENT_ENCODINGS => encodings = b,
            _ => {}
        }
    }
    if number == 0 {
        return None;
    }
    let (kind, bits) = match kind {
        1 => (Kind::Video(video_info(video)), 0),
        2 => {
            let (info, bits) = audio_info(audio);
            (Kind::Audio(info), bits)
        }
        17 => (Kind::Subtitle, 0),
        _ => return None,
    };
    let mut codec = codec(&codec_id, bits);
    let config = match codec {
        Codec::Flac => flac_streaminfo(private.strip_prefix(b"fLaC").unwrap_or(private)),
        _ => private.to_vec(),
    };
    let mut prefix = Vec::new();
    let encrypted = match encoding(encodings) {
        Encoding::None => false,
        Encoding::Prefix(p) => {
            prefix = p.to_vec();
            false
        }
        Encoding::Encrypted => true,
        Encoding::Other => {
            codec = Codec::Unknown;
            false
        }
    };
    let mut language = language_new.unwrap_or(language);
    if language == "und" {
        language.clear();
    }
    let track =
        Track { id: number, kind, codec, config, language, name, default, encrypted, preroll: preroll / 1000 };
    let skip_lines = if codec_id.starts_with(OLD_WEBVTT) { 2 } else { 0 };
    Some(Entry { track, delay, frame_duration, prefix, skip_lines })
}

fn codec(name: &str, bits: u8) -> Codec {
    let pcm = |float, big_endian| match bits {
        8 | 16 | 24 | 32 | 64 => Codec::Pcm(PcmFormat { bits, float, big_endian, signed: bits != 8 }),
        _ => Codec::Unknown,
    };
    match name {
        "V_VP8" => Codec::Vp8,
        "V_VP9" => Codec::Vp9,
        "V_AV1" => Codec::Av1,
        "V_MPEG4/ISO/AVC" => Codec::H264,
        "V_MPEGH/ISO/HEVC" => Codec::H265,
        "A_OPUS" => Codec::Opus,
        "A_VORBIS" => Codec::Vorbis,
        "A_FLAC" => Codec::Flac,
        "A_MPEG/L3" => Codec::Mp3,
        "A_PCM/INT/LIT" => pcm(false, false),
        "A_PCM/INT/BIG" => pcm(false, true),
        "A_PCM/FLOAT/IEEE" => pcm(true, false),
        "S_TEXT/UTF8" | "S_TEXT/ASCII" => Codec::SubRip,
        "S_TEXT/WEBVTT" => Codec::WebVtt,
        "S_TEXT/ASS" | "S_TEXT/SSA" | "S_ASS" | "S_SSA" => Codec::Ass,
        n if n.starts_with(OLD_WEBVTT) => Codec::WebVtt,
        n if n.starts_with("A_AAC") => Codec::Aac,
        n if n.starts_with("A_AC3") => Codec::Ac3,
        n if n.starts_with("A_EAC3") => Codec::Eac3,
        n if n.starts_with("A_DTS") => Codec::Dts,
        _ => Codec::Unknown,
    }
}

fn video_info(b: &[u8]) -> VideoInfo {
    let (mut width, mut height, mut dw, mut dh, mut unit, mut roll) = (0, 0, 0, 0, 0, 0.0);
    let pixels = |b| u32::try_from(uint(b)).unwrap_or(0);
    for (what, b) in Elements(b) {
        match what {
            id::PIXEL_WIDTH => width = pixels(b),
            id::PIXEL_HEIGHT => height = pixels(b),
            id::DISPLAY_WIDTH => dw = pixels(b),
            id::DISPLAY_HEIGHT => dh = pixels(b),
            id::DISPLAY_UNIT => unit = uint(b),
            id::PROJECTION => {
                roll = Elements(b).find(|e| e.0 == id::PROJECTION_ROLL).map_or(0.0, |e| float(e.1));
            }
            _ => {}
        }
    }
    let (mut display_width, mut display_height) = (width, height);
    if dw != 0 && dh != 0 {
        if unit == 0 {
            (display_width, display_height) = (dw, dh);
        } else if unit <= 3 {
            // centimetres, inches or a plain ratio: keep the height, take the shape
            let w = u64::from(height) * u64::from(dw) / u64::from(dh);
            display_width = u32::try_from(w).unwrap_or(width);
        }
    }
    // the roll is counter-clockwise, from -180 to 180
    let rotation = match roll as i32 {
        -90 => 90,
        90 => 270,
        180 | -180 => 180,
        _ => 0,
    };
    VideoInfo { width, height, display_width, display_height, rotation }
}

fn audio_info(b: &[u8]) -> (AudioInfo, u8) {
    let (mut rate, mut channels, mut bits) = (8000, 1, 0);
    for (what, b) in Elements(b) {
        match what {
            id::SAMPLING_FREQUENCY => rate = float(b) as u32,
            id::CHANNELS => channels = u16::try_from(uint(b)).unwrap_or(0),
            id::BIT_DEPTH => bits = u8::try_from(uint(b)).unwrap_or(0),
            _ => {}
        }
    }
    (AudioInfo { rate, channels }, bits)
}

enum Encoding<'a> {
    None,
    Prefix(&'a [u8]),
    Encrypted,
    /// Compression this crate does not undo (zlib, and the long-dead bzlib and lzo1x).
    Other,
}

fn encoding(b: &[u8]) -> Encoding<'_> {
    let mut found = Encoding::None;
    for (_, b) in Elements(b).filter(|e| e.0 == id::CONTENT_ENCODING) {
        let (mut kind, mut scope, mut algo, mut settings): (_, _, _, &[u8]) = (0, 1, 0, &[]);
        for (what, b) in Elements(b) {
            match what {
                id::CONTENT_ENCODING_TYPE => kind = int(b),
                id::CONTENT_ENCODING_SCOPE => scope = uint(b),
                id::CONTENT_COMPRESSION => {
                    for (what, b) in Elements(b) {
                        match what {
                            id::CONTENT_COMP_ALGO => algo = uint(b),
                            id::CONTENT_COMP_SETTINGS => settings = b,
                            _ => {}
                        }
                    }
                }
                _ => {}
            }
        }
        found = match (found, kind, scope, algo) {
            (_, 1, _, _) => return Encoding::Encrypted,
            (Encoding::None, 0, 1, 3) if settings.len() <= MAX_PREFIX => Encoding::Prefix(settings),
            _ => Encoding::Other,
        };
    }
    found
}
