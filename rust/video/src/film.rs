//! The film of a player: the file that the front part handed in, read and played by `video-core`.

use crate::decoder::{self, Decoder};
use crate::player::{Addon, Link};
use crate::remote::RemotePicture;
use crate::speaker::Early;
use c3container::{Codec, Error, Source, Track};
use meokit::fs::{self, File, Seek};
use meokit::sys::now_ms;
use video_core::codec::CodecId;
use video_core::wire::{Failure, FromPlayer};
use video_core::{Player, Refusal};

/// An open film file.
pub struct FilmFile {
    file: File,
    len: u64,
    pos: u64,
}

impl Source for FilmFile {
    fn len(&mut self) -> u64 {
        self.len
    }

    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error> {
        let io = |e: fs::Error| Error::Io(e.0);
        if pos != self.pos {
            self.pos = self.file.seek(Seek::Start(pos)).map_err(io)?;
        }
        let n = self.file.read(buf).map_err(io)?;
        self.pos += n as u64;
        Ok(n)
    }
}

pub struct Film {
    pub player: Player<FilmFile, Decoder>,
}

/// Longest time to look for the first picture before the film is shown without one.
const FIRST_PICTURE_MS: u32 = 3_000;

/// Read a film up to its first picture. This is where the first byte of the file is read. A decoder of the codec
/// add-on is asked for over `link` when the film needs one.
pub fn open(mut file: File, mut speaker: Early, mut addon: Addon, link: &mut Link) -> Result<Film, Failure> {
    let len = file.seek(Seek::End(0)).map_err(|_| Failure::Unsupported)?;
    let source = FilmFile { file, len, pos: len };
    // a decoder of the add-on was there and would not take this film
    let mut refused = false;
    let picture = |track: &Track| {
        let codec = match track.codec {
            Codec::H264 => CodecId::H264,
            Codec::H265 => CodecId::H265,
            other => return Decoder::new(other),
        };
        let (channel, memory) = addon.picture.take()?;
        link.send(FromPlayer::Needs { picture: Some(codec), sound: false });
        let opened = RemotePicture::open(channel, memory, &track.config);
        refused = opened.is_none();
        opened.map(Decoder::Addon)
    };
    let player = Player::open(source, picture);
    let mut player = player.map_err(|e| match e {
        Refusal::NoDecoder(Codec::H264) if !refused => Failure::NoH264,
        Refusal::NoDecoder(Codec::H265) if !refused => Failure::NoH265,
        _ => Failure::Unsupported,
    })?;
    player.add_sound(|track| {
        let decoder = match track.codec {
            // without the add-on the film plays on without its sound
            Codec::Aac => decoder::addon_sound(addon.sound.take(), link, &track.config)?,
            _ => decoder::sound(track)?,
        };
        let speaker = speaker.take(decoder.rate())?;
        Some((decoder, speaker))
    });
    let start = now_ms();
    while !player.is_ready() && now_ms().wrapping_sub(start) < FIRST_PICTURE_MS {
        player.step(0);
    }
    if player.is_ready() {
        player.update(0);
        if player.frame().is_none() {
            return Err(Failure::Unsupported);
        }
    }
    Ok(Film { player })
}
