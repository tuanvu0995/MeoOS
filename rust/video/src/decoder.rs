//! The decoders: the picture decoders behind one type (those of the system, and the codec add-on's program for H.264
//! and H.265; a decoder in hardware would be another variant), and the sound decoders of `audiodec`, `video-core` and
//! the add-on behind the player's trait.

use crate::player::Link;
use crate::remote::{Channel, RemotePicture, RemoteSound};
use alloc::boxed::Box;
use alloc::vec::Vec;
use c3container::{Codec, Kind, Track};
use c3video::Picture;
use video_core::wire::FromPlayer;
use video_core::{Decode, DecodeSound, Pcm, Trouble};

pub enum Decoder {
    Software(videodec::Decoder),
    /// H.264 or H.265, by the decoder program of the codec add-on.
    Addon(RemotePicture),
}

impl Decoder {
    /// The decoder for a codec, if it is built into the system.
    pub fn new(codec: Codec) -> Option<Decoder> {
        let codec = match codec {
            Codec::Av1 => videodec::Codec::Av1,
            Codec::Vp8 => videodec::Codec::Vp8,
            Codec::Vp9 => videodec::Codec::Vp9,
            _ => return None,
        };
        // One thread for each core; a player has at most 8 threads, the first included (the sandbox)
        let threads = meokit::thread::cores();
        let opened = videodec::Decoder::open_threaded(codec, threads).or_else(|_| videodec::Decoder::open(codec));
        opened.ok().map(Decoder::Software)
    }
}

fn trouble(e: videodec::Error) -> Trouble {
    match e {
        videodec::Error::Damaged => Trouble::Damaged,
        videodec::Error::TooLarge => Trouble::TooLarge,
        videodec::Error::NoMemory => Trouble::NoMemory,
    }
}

impl Decode for Decoder {
    fn send(&mut self, packet: &[u8], time: i64) -> Result<(), Trouble> {
        match self {
            Decoder::Software(d) => d.send(packet, time).map_err(trouble),
            Decoder::Addon(d) => d.send(packet, time),
        }
    }

    fn next(&mut self) -> Result<Option<(i64, Picture<'_>)>, Trouble> {
        match self {
            Decoder::Software(d) => d.next().map(|shown| shown.map(|s| (s.time, s.picture))).map_err(trouble),
            Decoder::Addon(d) => d.next(),
        }
    }

    fn flush(&mut self) {
        match self {
            Decoder::Software(d) => d.flush(),
            Decoder::Addon(d) => d.flush(),
        }
    }

    fn end(&mut self) -> Result<(), Trouble> {
        match self {
            Decoder::Software(_) => Ok(()),
            Decoder::Addon(d) => d.end(),
        }
    }
}

struct Compressed(audiodec::Decoder);

impl DecodeSound for Compressed {
    fn rate(&self) -> u32 {
        self.0.rate()
    }

    fn preroll(&self) -> u32 {
        self.0.preroll()
    }

    fn flush(&mut self) {
        self.0.flush();
    }

    fn decode(&mut self, packet: &[u8], out: &mut Vec<i16>) {
        // a damaged packet gives nothing; the player puts silence in its place
        let _ = self.0.decode(packet, out);
    }
}

/// The decoder for a sound track, if this system has one.
pub fn sound(track: &Track) -> Option<Box<dyn DecodeSound>> {
    let Kind::Audio(info) = track.kind else {
        return None;
    };
    let codec = match track.codec {
        Codec::Mp3 => audiodec::Codec::Mp3,
        Codec::Opus => audiodec::Codec::Opus,
        Codec::Vorbis => audiodec::Codec::Vorbis,
        Codec::Flac => audiodec::Codec::Flac,
        Codec::Pcm(format) => return Some(Box::new(Pcm::new(format, info.rate, info.channels)?)),
        _ => return None,
    };
    let decoder = audiodec::Decoder::open(codec, &track.config, info.rate, u32::from(info.channels)).ok()?;
    Some(Box::new(Compressed(decoder)))
}

/// The add-on's decoder for AAC sound, asked for over `link`; `None` without the add-on.
pub fn addon_sound(channel: Option<Channel>, link: &mut Link, config: &[u8]) -> Option<Box<dyn DecodeSound>> {
    let channel = channel?;
    link.send(FromPlayer::Needs { picture: None, sound: true });
    Some(Box::new(RemoteSound::open(channel, config)?))
}
