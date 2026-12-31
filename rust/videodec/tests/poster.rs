mod common;

use c3container::{Error, Source};
use common::CLIPS;
use videodec::poster::{poster, Failure, Image};

const PLAIN: &[u8] = include_bytes!("../../c3container/tests/data/plain.mp4");
const SONG: &[u8] = include_bytes!("../../c3container/tests/data/song.m4a");

#[test]
fn a_frame_that_fits() {
    for (codec, file) in CLIPS {
        let p = poster(file, 32, 32).unwrap();
        assert_eq!((p.width, p.height, p.duration), (96, 64, Some(1_200_000)), "{codec:?}");
        let Ok(Image::Pixels { width, height, pixels }) = p.image else { panic!("{codec:?}: {:?}", p.image) };
        assert_eq!((width, height, pixels.len()), (32, 21, 32 * 21));
        assert!(pixels.iter().any(|&p| p != pixels[0]), "{codec:?}: one colour");
    }
}

/// Stops answering after `left` bytes.
struct Limited<'a> {
    file: &'a [u8],
    left: usize,
}

impl Source for Limited<'_> {
    fn len(&mut self) -> u64 {
        self.file.len() as u64
    }

    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error> {
        let n = self.file.read_at(pos, buf)?;
        self.left = self.left.checked_sub(n).ok_or(Error::Io(-5))?;
        Ok(n)
    }
}

#[test]
fn a_source_that_stops_answering() {
    let file = CLIPS[3].1;
    for left in (0..3 * file.len()).step_by(101) {
        match poster(Limited { file, left }, 32, 32) {
            Ok(p) => assert!(p.image.is_ok() || p.image == Err(Failure::Io(-5))),
            Err(e) => assert_eq!(e, Failure::Io(-5)),
        }
    }
}

#[test]
fn small_videos_are_not_enlarged() {
    let Ok(Image::Pixels { width, height, .. }) = poster(CLIPS[3].1, 1000, 1000).unwrap().image else { panic!() };
    assert_eq!((width, height), (96, 64));
}

#[test]
fn without_a_decoder_the_size_and_length_are_known() {
    let p = poster(PLAIN, 32, 32).unwrap(); // H.264
    assert_eq!(p.image, Err(Failure::NoDecoder));
    assert!(p.width > 0 && p.height > 0 && p.duration.is_some());
}

#[test]
fn other_files() {
    assert_eq!(poster(SONG, 32, 32), Err(Failure::NotVideo));
    assert_eq!(poster(&b"just some text, not a video"[..], 32, 32), Err(Failure::NotVideo));
    assert!(poster(&CLIPS[3].1[..100], 32, 32).is_err());
}

#[test]
fn damaged_files() {
    let mut n = 1u64;
    for _ in 0..3000 {
        n = n.wrapping_mul(0x5851_F42D_4C95_7F2D).wrapping_add(0x1405_7B7E_F767_814F);
        let mut file = CLIPS[(n >> 60) as usize % CLIPS.len()].1.to_vec();
        for shift in [20, 28, 36] {
            let i = (n >> shift) as usize % file.len();
            file[i] ^= (n >> 48) as u8 | 1;
        }
        let _ = poster(&file[..], 40, 40);
    }
}
