//! Any song file through one interface. `audiodec` reads files that hold one codec (MP3, FLAC, Ogg...), and
//! `c3container` reads containers (`.m4a`, and the sound of MP4, Matroska and WebM files); this crate picks.
//!
//! | Call | For |
//! |---|---|
//! | [`describe`] | title, artist, album, length and cover, without decoding: the scan, previews in Files |
//! | [`Song`] | playing |
//! | [`cover_id`] | a number that names an embedded cover |
//! | [`cover_rank`] | which picture in a folder is the cover of the songs in it |
//!
//! Input is untrusted. This crate and the readers have no `unsafe` code, and [`describe`] never starts a decoder.
//! [`Song`] with an Opus stream runs libopus, which is C.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

extern crate alloc;

mod container;
mod source;
mod tags;

pub use audiodec::{Chunk, Codec, Cover, Error, Info, Tags};
pub use source::Source;

use alloc::boxed::Box;
use audiodec::AudioFile;
use container::ContainerSong;
use source::{is_container, Limited, Sequential};

/// [`describe`] gives up when a file makes it read more than this. It bounds the memory as well.
pub const MAX_DESCRIBE_BYTES: u64 = 32 << 20;

/// Reads what a file says about itself. For a container, `rate` and `channels` are the container's word.
pub fn describe(source: impl Source) -> Result<(Info, Tags), Error> {
    let mut source = Limited::new(source, MAX_DESCRIBE_BYTES);
    if is_container(&mut source)? {
        container::describe(source)
    } else {
        audiodec::describe(Sequential::new(source))
    }
}

enum Kind {
    Plain(Box<AudioFile>),
    Container(Box<ContainerSong>),
}

/// An open song. From its start to its end it gives exactly the music, so songs of one album join without a gap.
pub struct Song(Kind);

impl Song {
    pub fn open(mut source: impl Source + 'static) -> Result<Song, Error> {
        Ok(Song(if is_container(&mut source)? {
            Kind::Container(Box::new(ContainerSong::open(source)?))
        } else {
            Kind::Plain(Box::new(AudioFile::open(Sequential::new(source))?))
        }))
    }

    pub fn info(&self) -> &Info {
        match &self.0 {
            Kind::Plain(f) => f.info(),
            Kind::Container(f) => f.info(),
        }
    }

    /// Decodes the next piece; `None` is the end. Damaged packets are skipped.
    pub fn next_chunk(&mut self) -> Result<Option<Chunk<'_>>, Error> {
        match &mut self.0 {
            Kind::Plain(f) => f.next_chunk(),
            Kind::Container(f) => f.next_chunk(),
        }
    }

    /// Jumps: the next chunk starts at `frame`. A place behind the end is the end.
    pub fn seek(&mut self, frame: u64) -> Result<(), Error> {
        match &mut self.0 {
            Kind::Plain(f) => f.seek(frame),
            Kind::Container(f) => f.seek(frame),
        }
    }
}

/// A number for the bytes of a cover, never 0. The songs of an album carry the same picture, so a cache that files
/// thumbnails under it holds each cover once. It is a plain hash (FNV-1a): a made-up file can have the number of
/// another cover, so use it for nothing but showing pictures.
pub fn cover_id(picture: &[u8]) -> u64 {
    let hash = picture
        .iter()
        .fold(0xcbf2_9ce4_8422_2325, |h: u64, &b| (h ^ u64::from(b)).wrapping_mul(0x0100_0000_01b3));
    hash.max(1)
}

/// How good a picture with this file name is as the cover of the songs beside it: 0 is best, `None` is no cover.
/// Take the lowest in a folder when a song has no cover of its own.
pub fn cover_rank(file: &str) -> Option<usize> {
    const NAMES: [&str; 4] = ["cover", "folder", "front", "album"];
    const TYPES: [&str; 3] = ["jpg", "jpeg", "png"];
    let (name, kind) = file.rsplit_once('.')?;
    let place = |list: &[&str], x: &str| list.iter().position(|l| l.eq_ignore_ascii_case(x));
    Some(place(&NAMES, name)? * TYPES.len() + place(&TYPES, kind)?)
}

#[cfg(test)]
mod tests {
    use super::{cover_id, cover_rank};

    #[test]
    fn a_cover_has_a_number() {
        // the published value of FNV-1a for "foobar"
        assert_eq!(cover_id(b"foobar"), 0x8594_4171_f739_67e8);
    }

    #[test]
    fn covers_beside_the_songs() {
        let best = |names: &[&'static str]| {
            names
                .iter()
                .copied()
                .filter(|n| cover_rank(n).is_some())
                .min_by_key(|n| cover_rank(n))
        };
        assert_eq!(
            best(&["back.jpg", "Folder.JPG", "cover.png", "front.jpeg"]),
            Some("cover.png")
        );
        assert_eq!(best(&["cover", "cover.mp3", "a.jpg", ".jpg"]), None);
    }
}
