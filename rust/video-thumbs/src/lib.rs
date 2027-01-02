//! Previews of video files: joins `thumbs`, which talks to the program that shows the files, and `videodec`, which
//! finds the picture.
//!
//! The decoders are C code that reads files from anywhere, so this belongs in a helper process that has given up
//! every right. That program passes `handle` to `thumbs::server::serve_media`. See docs/apps/video-decoding.md.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

use c3container::Source;
use c3pixel::{Image, Picture};
use thumbs::protocol::ORIGINAL_MAX;
use thumbs::server::{self, Answer, File, NewUnzip, Pipes};
use thumbs::{Failure, Media};
use videodec::poster::{self, poster};

/// The file of a request, as the container readers want it.
struct Ranges<'a, 'b, P: Pipes>(&'a mut File<'b, P>);

impl<P: Pipes> Source for Ranges<'_, '_, P> {
    fn len(&mut self) -> u64 {
        self.0.len()
    }

    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, c3container::Error> {
        self.0.read_at(pos, buf).map_err(|_| c3container::Error::Io(-5))
    }
}

/// Answer one media request: size, length and a picture of at most `max_side` on its longer side. With 0 there is no
/// picture, and it is no failure that one could not be made. `unzip` is for covers that are PNG files.
///
/// `Media::cover` stays 0: covers of videos are not shared between files.
pub fn handle<P: Pipes>(file: &mut File<'_, P>, max_side: u16, unzip: NewUnzip) -> Answer {
    let found = match poster(Ranges(file), max_side.into(), max_side.into()) {
        Ok(found) => found,
        Err(e) => return Answer { failure: Some(failure(e)), ..Answer::default() },
    };
    let mut answer = Answer {
        original: original(found.width, found.height),
        media: Media { duration: found.duration.and_then(|d| u64::try_from(d).ok()), ..Media::default() },
        ..Answer::default()
    };
    if max_side > 0 {
        match found.image.map_err(failure).and_then(|image| picture(image, max_side, unzip)) {
            Ok(picture) => answer.picture = Some(picture),
            Err(e) => answer.failure = Some(e),
        }
    }
    answer
}

fn picture(image: poster::Image, side: u16, unzip: NewUnzip) -> Result<Picture, Failure> {
    match image {
        poster::Image::Pixels { width, height, pixels } => {
            Image::from_vec(pixels, width, height).map(Picture::opaque).ok_or(Failure::Invalid)
        }
        poster::Image::Cover(file) => server::preview(&file, side, unzip).map(|(p, _)| p).map_err(server::failure),
    }
}

/// The size for the reply; (0, 0), which means unknown, when it is not one that the client accepts: it would take the
/// reply for nonsense and restart the helper.
fn original(width: u32, height: u32) -> (u32, u32) {
    let known = |v| (1..=ORIGINAL_MAX).contains(&v);
    if known(width) && known(height) {
        (width, height)
    } else {
        (0, 0)
    }
}

fn failure(e: poster::Failure) -> Failure {
    match e {
        poster::Failure::NotVideo => Failure::Unsupported,
        poster::Failure::Damaged | poster::Failure::Io(_) => Failure::Invalid,
        poster::Failure::NoDecoder => Failure::NoDecoder,
        poster::Failure::TooLarge => Failure::TooLarge,
        poster::Failure::NoMemory => Failure::OutOfMemory,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sizes_that_the_client_refuses_are_left_out() {
        assert_eq!(original(16384, 1), (16384, 1));
        assert_eq!(original(16385, 100), (0, 0));
        assert_eq!(original(100, 0), (0, 0));
    }
}
