//! Whole files: length, place and quality of the sound, tags, jumps, damage.
mod common;

use audiodec::{AudioFile, Codec, Error, Source};
use common::*;

/// File, codec, rate, channels, frames, least SNR in dB (0: not compared, the channels are not the original's).
const FILES: [(&str, Codec, u32, u32, usize, f64); 9] = [
    ("tone.mp3", Codec::Mp3, 44_100, 2, 66_150, 25.0),
    ("vbr-mono.mp3", Codec::Mp3, 44_100, 1, 66_150, 0.0),
    ("tone.flac", Codec::Flac, 44_100, 2, 66_150, 85.0),
    ("tone24.flac", Codec::Flac, 44_100, 2, 22_050, 85.0),
    ("tone.ogg", Codec::Vorbis, 44_100, 2, 66_150, 35.0),
    ("tone.opus", Codec::Opus, 48_000, 2, 72_000, 35.0),
    ("surround.ogg", Codec::Vorbis, 44_100, 6, 22_050, 0.0),
    ("alaw.wav", Codec::Pcm, 44_100, 2, 8_820, 35.0),
    ("tagged.wav", Codec::Pcm, 44_100, 2, 4_410, 85.0),
];

#[test]
fn sound_has_the_right_length_place_and_quality() {
    for (name, codec, rate, channels, frames, least) in FILES {
        let mut file = open(name);
        let info = *file.info();
        assert_eq!(
            (info.codec, info.rate, info.channels),
            (codec, rate, channels),
            "{name}"
        );
        assert_eq!(info.frames, Some(frames as u64), "{name}");
        let pcm = decode_all(&mut file);
        assert_eq!(pcm.len(), frames * 2, "{name}");
        if least > 0.0 {
            let snr = snr(&original(rate, frames), &pcm);
            assert!(snr >= least, "{name}: {snr:.1} dB");
        }
        assert_eq!(file.next_chunk(), Ok(None), "{name}");
    }
}

#[test]
fn mono_goes_to_both_sides() {
    let pcm = decode_all(&mut open("vbr-mono.mp3"));
    assert!(pcm.chunks(2).all(|f| f[0] == f[1]));
}

#[test]
fn jump_gives_the_same_samples_as_reading_through() {
    for (name, ..) in FILES {
        let mut file = open(name);
        let all = decode_all(&mut file);
        let frames = all.len() / 2;
        for target in [0, 1, frames / 3, frames / 2 + 7, frames - 100, 5] {
            file.seek(target as u64).unwrap();
            let chunk = file
                .next_chunk()
                .unwrap()
                .unwrap_or_else(|| panic!("{name}: no data at {target}"));
            assert_eq!(chunk.start, target as u64, "{name}");
            let expected = &all[target * 2..][..chunk.samples.len()];
            let worst = chunk
                .samples
                .iter()
                .zip(expected)
                .map(|(a, b)| a.abs_diff(*b))
                .max()
                .unwrap();
            // Opus never settles to the last bit: its filters have a long memory.
            let allowed = if name.ends_with("opus") {
                500
            } else {
                1
            };
            assert!(worst <= allowed, "{name}: off by {worst} after a jump to {target}");
        }
        file.seek(u64::MAX).unwrap();
        assert_eq!(file.next_chunk(), Ok(None), "{name}: behind the end");
    }
}

#[test]
fn tags() {
    for name in ["tone.mp3", "tone.flac", "tone.ogg", "tone.opus"] {
        let t = open(name).tags();
        assert_eq!(t.title.as_deref(), Some("\u{0110}\u{00ea}m tr\u{1eaf}ng"), "{name}");
        assert_eq!(t.artist.as_deref(), Some("Mai Harbour"), "{name}");
        assert_eq!(t.album.as_deref(), Some("Paper Boats"), "{name}");
        assert_eq!(t.album_artist.as_deref(), Some("Various"), "{name}");
        assert_eq!(t.genre.as_deref(), Some("Folk"), "{name}");
        assert_eq!(
            (t.year, t.track, t.track_total, t.disc, t.disc_total),
            (Some(2024), Some(3), Some(9), Some(1), Some(2))
        );
    }
    for name in ["tone.mp3", "tone.flac"] {
        assert_eq!(open(name).tags().cover.unwrap().data, fixture("cover.png"), "{name}");
    }
    let wav = open("tagged.wav").tags();
    assert_eq!(
        (wav.artist.as_deref(), wav.album.as_deref()),
        (Some("Mai Harbour"), Some("Paper Boats"))
    );
}

#[test]
fn other_data_is_refused() {
    let noise: Vec<u8> = (0..200_000u32)
        .map(|i| (i.wrapping_mul(2_654_435_761) >> 13) as u8)
        .collect();
    for data in [
        Vec::new(),
        vec![0; 100_000],
        fixture("cover.png"),
        b"#EXTM3U\n".to_vec(),
        noise,
    ] {
        assert_eq!(AudioFile::open(Memory::new(data)).err(), Some(Error::Unsupported));
    }
}

#[test]
fn a_file_cut_short_plays_up_to_the_cut() {
    for name in ["tone.mp3", "tone.flac", "tone.ogg", "tone.opus"].into_iter() {
        let mut data = fixture(name);
        let whole = decode_all(&mut open(name)).len();
        data.truncate(data.len() * 3 / 4);
        let part = decode_all(&mut AudioFile::open(Memory::new(data)).unwrap_or_else(|e| panic!("{name}: {e}"))).len();
        assert!(part > whole / 3 && part < whole, "{name}: {part} of {whole}");
    }
}

#[test]
fn a_failing_disk_is_not_a_damaged_file() {
    struct Failing(Memory);
    impl Source for Failing {
        fn read(&mut self, buf: &mut [u8]) -> Result<usize, Error> {
            if self.0.pos > 60_000 {
                Err(Error::Io)
            } else {
                self.0.read(buf)
            }
        }
        fn seek(&mut self, pos: u64) -> Result<(), Error> {
            self.0.seek(pos)
        }
        fn len(&self) -> u64 {
            self.0.len()
        }
    }
    let mut data = fixture("tone.flac");
    data.extend_from_within(20_000..);
    data.extend_from_within(20_000..);
    let result = AudioFile::open(Failing(Memory::new(data))).and_then(|mut f| loop {
        if f.next_chunk()?.is_none() {
            return Ok(());
        }
    });
    assert_eq!(result, Err(Error::Io));
}

#[test]
fn a_description_needs_no_decoder_and_says_the_same() {
    for name in [
        "tone.mp3",
        "vbr-mono.mp3",
        "tone.flac",
        "tone24.flac",
        "tone.ogg",
        "surround.ogg",
        "tone.opus",
        "tagged.wav",
        "alaw.wav",
    ]
    {
        let mut file = open(name);
        let (info, tags) = audiodec::describe(Memory::new(fixture(name))).unwrap();
        assert_eq!((info, tags), (*file.info(), file.tags()), "{name}");
    }
    assert_eq!(
        audiodec::describe(Memory::new(fixture("cover.png"))),
        Err(audiodec::Error::Unsupported)
    );
}
