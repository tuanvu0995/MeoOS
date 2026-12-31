//! One still picture that stands for a video, for file lists and previews.

use crate::{Codec, Decoder, Error};
use alloc::vec::Vec;
use c3container::{Kind, Packet, Reader, Source, Track};
use c3video::{fit, Converter, Picture};

/// Packets tried after the key frame before giving up on a damaged place.
const MAX_PACKETS: usize = 32;
/// Largest embedded cover handed on.
const MAX_COVER: usize = 16 << 20;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Failure {
    /// The source failed, with its own code.
    Io(i32),
    /// Not a file with a video track that `c3container` reads.
    NotVideo,
    Damaged,
    /// No decoder for this codec here: H.264 and H.265 come with their packages. Also for copy protected files.
    NoDecoder,
    TooLarge,
    NoMemory,
}

impl From<c3container::Error> for Failure {
    fn from(e: c3container::Error) -> Failure {
        match e {
            c3container::Error::Io(code) => Failure::Io(code),
            c3container::Error::Unsupported => Failure::NotVideo,
            c3container::Error::TooLarge => Failure::TooLarge,
            _ => Failure::Damaged,
        }
    }
}

impl From<Error> for Failure {
    fn from(e: Error) -> Failure {
        match e {
            Error::Damaged => Failure::Damaged,
            Error::TooLarge => Failure::TooLarge,
            Error::NoMemory => Failure::NoMemory,
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Image {
    /// Rows of `width` pixels, `0x00RRGGBB`, turned the right way up.
    Pixels { width: usize, height: usize, pixels: Vec<u32> },
    /// The cover that the author put into the file, a JPEG or PNG file of any size.
    Cover(Vec<u8>),
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Poster {
    /// The size at which the video is shown, after turning.
    pub width: u32,
    pub height: u32,
    /// In microseconds; `None` when it cannot be found out.
    pub duration: Option<i64>,
    /// The size and the length are right even when there is no picture.
    pub image: Result<Image, Failure>,
}

/// The cover of a video, or else its last key frame within the first tenth (the first one when the file does not state
/// its length), scaled down to fit `max_width` x `max_height`. Reads the file's header and one place in the middle, and
/// decodes one frame. With a size of 0 it only reads what the file says about itself: nothing is decoded and `image`
/// is `Err(Failure::NoDecoder)`.
pub fn poster<S: Source>(source: S, max_width: usize, max_height: usize) -> Result<Poster, Failure> {
    let mut reader = Reader::open(source)?;
    let video = |t: &Track| matches!(t.kind, Kind::Video(_));
    let tracks = reader.tracks();
    let chosen = tracks.iter().position(|t| video(t) && t.default).or_else(|| tracks.iter().position(video));
    let index = chosen.ok_or(Failure::NotVideo)?;
    let Kind::Video(info) = tracks[index].kind else { return Err(Failure::NotVideo) };
    let sideways = matches!(info.rotation, 90 | 270);
    let shown = if sideways {
        (info.display_height, info.display_width)
    } else {
        (info.display_width, info.display_height)
    };
    let codec = match tracks[index].codec {
        _ if tracks[index].encrypted => None,
        c3container::Codec::Av1 => Some(Codec::Av1),
        c3container::Codec::Vp8 => Some(Codec::Vp8),
        c3container::Codec::Vp9 => Some(Codec::Vp9),
        _ => None,
    };
    for i in 0..reader.tracks().len() {
        reader.enable(i, i == index);
    }
    let stated = reader.duration();
    let wanted = max_width > 0 && max_height > 0;
    let image = match (wanted.then(|| cover(&reader)).flatten(), codec.filter(|_| wanted)) {
        (Some(cover), _) => Ok(Image::Cover(cover)),
        (None, None) => Err(Failure::NoDecoder),
        (None, Some(codec)) => {
            let size = (max_width.max(1), max_height.max(1));
            frame(&mut reader, codec, stated.unwrap_or(0) / 10, shown, info.rotation, size)
        }
    };
    // finding the length can read a lot, and a source may stop answering: the picture is safe by then
    let duration = stated.or_else(|| reader.measure_duration().ok()).filter(|&d| d > 0);
    Ok(Poster { width: shown.0, height: shown.1, duration, image })
}

fn cover<S: Source>(reader: &Reader<S>) -> Option<Vec<u8>> {
    // 13 is JPEG, 14 is PNG
    let tags = reader.mp4_tags();
    let is_cover = |t: &&c3container::mp4::Tag| &t.key == b"covr" && matches!(t.kind, 13 | 14);
    let value = tags.iter().find(is_cover)?.value;
    (!value.is_empty() && value.len() <= MAX_COVER).then(|| value.to_vec())
}

fn frame<S: Source>(
    reader: &mut Reader<S>, codec: Codec, time: i64, shown: (u32, u32), rotation: u16, max: (usize, usize),
) -> Result<Image, Failure> {
    let mut decoder = Decoder::open(codec)?;
    reader.seek(time)?;
    let mut packet = Packet::default();
    let mut failure = Failure::Damaged;
    for _ in 0..MAX_PACKETS {
        if !reader.read(&mut packet)? {
            break;
        }
        let sent = decoder.send(&packet.data, packet.time);
        match sent.and_then(|()| decoder.next()) {
            Ok(Some(found)) => return draw(&found.picture, shown, rotation, max),
            Ok(None) => {}
            Err(e) => failure = e.into(),
        }
    }
    Err(failure)
}

/// Scale a picture down. `Converter` skips rows and columns below half size, so it draws a few times larger first and
/// blocks of pixels are averaged.
fn draw(picture: &Picture, shown: (u32, u32), rotation: u16, max: (usize, usize)) -> Result<Image, Failure> {
    let sideways = matches!(rotation, 90 | 270);
    let coded = if sideways { (picture.height, picture.width) } else { (picture.width, picture.height) };
    let (w, h) = if shown.0 == 0 || shown.1 == 0 { coded } else { (shown.0 as usize, shown.1 as usize) };
    let (width, height) = fit(w, h, max.0.min(w), max.1.min(h));
    let times = (coded.0 / width).min(coded.1 / height).clamp(1, 4);
    let (wide, high) = (width * times, height * times);
    let mut large = Vec::new();
    large.try_reserve_exact(wide * high).map_err(|_| Failure::NoMemory)?;
    large.resize(wide * high, 0);
    if !Converter::new().draw(picture, rotation, &mut large, wide, wide, high) {
        return Err(Failure::Damaged);
    }
    if times == 1 {
        return Ok(Image::Pixels { width, height, pixels: large });
    }
    // each block goes to a place at or before its own first pixel, so one buffer is enough
    let count = (times * times) as u32;
    for y in 0..height {
        for x in 0..width {
            let mut sum = [count / 2; 3];
            for row in 0..times {
                let start = (y * times + row) * wide + x * times;
                for p in &large[start..start + times] {
                    sum[0] += p >> 16 & 0xFF;
                    sum[1] += p >> 8 & 0xFF;
                    sum[2] += p & 0xFF;
                }
            }
            large[y * width + x] = ((sum[0] / count) << 16) | ((sum[1] / count) << 8) | (sum[2] / count);
        }
    }
    large.truncate(width * height);
    large.shrink_to_fit();
    Ok(Image::Pixels { width, height, pixels: large })
}
