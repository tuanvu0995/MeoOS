//! The work of the helper process for songs. A program that lists songs (Files, the scan of Music) does not read
//! them itself: it starts a helper without file rights and talks to it through `thumbs::Client` with
//! `Kind::Media`. The helper program calls [`serve`] and does nothing else.
//!
//! A panic in here costs the client one file. Design: docs/apps/audio-decoding.md, protocol: docs/apps/images.md.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

extern crate alloc;

mod source;

use songfile::{Cover, Error, Info, Tags};
use source::Ranges;
use thumbs::server::{failure, preview, serve_media, Answer, File, NewUnzip, Pipes};
use thumbs::{Failure, Media};

/// Answers requests until the input ends. `unzip` unpacks covers that are PNG files.
pub fn serve<P: Pipes + Send + Sync>(pipes: &mut P, unzip: NewUnzip) {
    serve_media(pipes, |file, max_side| answer(file, max_side, unzip));
}

/// A cover that cannot be shown is a failure too, but the answer still has the texts and the length.
fn answer<P: Pipes + Send + Sync>(file: &mut File<'_, P>, max_side: u16, unzip: NewUnzip) -> Answer {
    let (info, mut tags) = match songfile::describe(Ranges::new(file)) {
        Ok(found) => found,
        Err(e) => {
            let failure = match e {
                Error::Unsupported => Failure::Unsupported,
                _ => Failure::Invalid,
            };
            return Answer {
                failure: Some(failure),
                ..Answer::default()
            };
        }
    };
    let cover = tags.cover.take();
    let mut answer = Answer {
        media: media(&info, tags, cover.as_ref()),
        ..Answer::default()
    };
    if let Some(cover) = cover.filter(|_| max_side > 0) {
        match preview(&cover.data, max_side, unzip) {
            Ok((picture, original)) => {
                answer.picture = Some(picture);
                answer.original = original;
            }
            Err(e) => answer.failure = Some(failure(e)),
        }
    }
    answer
}

fn media(info: &Info, tags: Tags, cover: Option<&Cover>) -> Media {
    let micros = |frames| u128::from(frames) * 1_000_000 / u128::from(info.rate.max(1));
    Media {
        duration: info.frames.and_then(|n: u64| u64::try_from(micros(n)).ok()),
        cover: cover.map_or(0, |c| songfile::cover_id(&c.data)),
        title: tags.title.unwrap_or_default(),
        artist: tags.artist.or(tags.album_artist).unwrap_or_default(),
        album: tags.album.unwrap_or_default(),
    }
}
