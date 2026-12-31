//! Songs in containers, and that the other files take the way through audiodec.
use songfile::{describe, Codec, Error, Song, Source};

struct Memory(Vec<u8>);

impl Source for Memory {
    fn size(&self) -> u64 {
        self.0.len() as u64
    }
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error> {
        let rest = &self.0[self.0.len().min(pos as usize)..];
        let n = rest.len().min(buf.len());
        buf[..n].copy_from_slice(&rest[..n]);
        Ok(n)
    }
}

fn fixture(name: &str) -> Memory {
    Memory(std::fs::read(format!("{}/tests/fixtures/{name}", env!("CARGO_MANIFEST_DIR"))).unwrap())
}

const FRAMES: usize = 72_000;

/// What tests/fixtures/make.py encoded.
fn original(i: usize) -> [f64; 2] {
    let i = i as f64;
    [0.05, 0.08].map(|f| 9000.0 * (i * f + i * i * 2e-7).sin())
}

fn rest(song: &mut Song) -> (usize, Vec<i16>) {
    let (mut first, mut all) = (None, Vec::new());
    while let Some(c) = song.next_chunk().unwrap() {
        let start = *first.get_or_insert(c.start as usize);
        assert_eq!(c.start as usize, start + all.len() / 2);
        all.extend_from_slice(c.samples);
    }
    (first.unwrap_or(0), all)
}

#[test]
fn containers_give_exactly_the_music() {
    for (name, codec, decibels) in [
        ("tagged.m4a", Codec::Opus, 25.0),
        ("opus.mp4", Codec::Opus, 25.0),
        ("flac.mkv", Codec::Flac, 75.0),
    ] {
        let mut song = Song::open(fixture(name)).unwrap();
        let info = *song.info();
        assert_eq!(
            (info.codec, info.rate, info.channels, info.duration_ms()),
            (codec, 48_000, 2, Some(1500)),
            "{name}"
        );
        let (start, all) = rest(&mut song);
        assert_eq!((start, all.len() / 2), (0, FRAMES), "{name}");
        let (mut signal, mut noise) = (0.0, 0.0);
        for i in 2000..FRAMES - 2000 {
            for (c, s) in original(i).into_iter().enumerate() {
                signal += s * s;
                noise += (s - f64::from(all[i * 2 + c])).powi(2);
            }
        }
        let snr = 10.0 * (signal / noise).log10();
        assert!(snr > decibels, "{name}: {snr:.1} dB");

        // a jump gives the same sound as playing up to there; Opus settles to within a little noise
        for at in [50_001, 7, 30_000, 0, 71_999] {
            song.seek(at as u64).unwrap();
            let (start, part) = rest(&mut song);
            assert_eq!((start, part.len() / 2), (at, FRAMES - at), "{name}");
            let off = part
                .iter()
                .zip(&all[at * 2..])
                .map(|(a, b)| a.abs_diff(*b))
                .max()
                .unwrap();
            assert!(
                off <= if codec == Codec::Flac { 0 } else { 500 },
                "{name}: off by {off} at {at}"
            );
        }
        for at in [FRAMES as u64, u64::MAX] {
            song.seek(at).unwrap();
            assert_eq!(song.next_chunk(), Ok(None));
        }
    }
}

#[test]
fn the_tags_of_an_m4a_file() {
    let (info, t) = describe(fixture("tagged.m4a")).unwrap();
    assert_eq!((info.codec, info.duration_ms()), (Codec::Opus, Some(1500)));
    let texts = [t.title, t.artist, t.album, t.album_artist, t.genre].map(|t| t.unwrap());
    assert_eq!(texts, ["Đêm trắng", "Mai Harbour", "Paper Boats", "Various", "Pop"]);
    assert_eq!(
        (t.year, t.track, t.track_total, t.disc, t.disc_total),
        (Some(2024), Some(3), Some(12), Some(1), Some(2))
    );
    assert!(t.compilation);
    let cover = std::fs::read("../audiodec/tests/fixtures/cover.png").unwrap();
    assert_eq!(t.cover.unwrap().data, cover);
}

#[test]
fn other_files_go_to_audiodec() {
    for name in [
        "tone.mp3",
        "tone.flac",
        "tone.ogg",
        "tone.opus",
        "tagged.wav",
    ] {
        let file = || fixture(&format!("../../../audiodec/tests/fixtures/{name}"));
        let mut song = Song::open(file()).unwrap();
        assert_eq!(describe(file()).unwrap().0, *song.info(), "{name}");
        assert!(song.next_chunk().unwrap().is_some());
        song.seek(1000).unwrap();
        assert_eq!(song.next_chunk().unwrap().unwrap().start, 1000);
    }
}

#[test]
fn what_it_cannot_play() {
    for name in ["alac.m4a", "make.py"] {
        assert_eq!(describe(fixture(name)).err(), Some(Error::Unsupported), "{name}");
        assert_eq!(Song::open(fixture(name)).err(), Some(Error::Unsupported), "{name}");
    }
    assert_eq!(describe(Memory(vec![])).err(), Some(Error::Unsupported));
}

/// There is no AAC decoder: an .m4a file with AAC is named for what it is and refused as unsupported, not damaged.
#[test]
fn aac_is_refused() {
    let song = || fixture("../../../c3container/tests/data/song.m4a");
    let codec = describe(song()).unwrap().0.codec;
    assert_eq!((codec, codec.supported()), (Codec::Aac, false));
    assert_eq!(Song::open(song()).err(), Some(Error::Unsupported));
}

/// A tag that claims to be huge must not be read whole.
#[test]
fn describing_reads_a_limited_amount() {
    struct Endless(std::sync::Arc<std::sync::atomic::AtomicU64>, &'static [u8]);
    impl Source for Endless {
        fn size(&self) -> u64 {
            1 << 40
        }
        fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error> {
            for (i, b) in buf.iter_mut().enumerate() {
                *b = self.1.get(pos as usize + i).copied().unwrap_or(0);
            }
            self.0.fetch_add(buf.len() as u64, std::sync::atomic::Ordering::Relaxed);
            Ok(buf.len())
        }
    }
    for head in [
        &b"ID3\x04\0\0\x7f\x7f\x7f\x7fAPIC\x7f\x7f\x7f\x70\0\0"[..],
        b"fLaC\x06\xff\xff\xff",
        b"\0\0\0\x10ftypM4A \0\0\0\0\xf0\0\0\0moov",
        b"OggS",
        b"",
    ] {
        let read = std::sync::Arc::default();
        assert!(describe(Endless(std::sync::Arc::clone(&read), head)).is_err());
        let read = read.load(std::sync::atomic::Ordering::Relaxed);
        assert!(read <= songfile::MAX_DESCRIBE_BYTES + (1 << 20), "{head:?}: {read}");
    }
}

/// See audiodec/tests/damage.rs. A longer run: `SONGFILE_FUZZ_SECONDS=60`.
#[test]
fn damaged_containers_do_not_panic() {
    let seconds = std::env::var("SONGFILE_FUZZ_SECONDS")
        .ok()
        .and_then(|s| s.parse().ok())
        .unwrap_or(1);
    let files = ["tagged.m4a", "opus.mp4", "flac.mkv"].map(|n| fixture(n).0);
    let start = std::time::Instant::now();
    let (mut r, mut count, mut opened) = (0x9e37_79b9_7f4a_7c15u64, 0usize, 0usize);
    let mut below = |n: usize| {
        r ^= r << 13;
        r ^= r >> 7;
        r ^= r << 17;
        (r >> 8) as usize % n
    };
    while start.elapsed().as_secs() < seconds {
        let mut data = files[count % files.len()].clone();
        for _ in 0..1 + below(6) {
            // the headers are at the start or at the end
            let range = 3000.min(data.len());
            let at = [below(range), data.len() - 1 - below(range), below(data.len())][below(3)];
            data[at] = [0, 0xff, below(256) as u8, data[at] ^ 1 << below(8)][below(4)];
        }
        count += 1;
        let _ = describe(Memory(data.clone()));
        let Ok(mut song) = Song::open(Memory(data)) else {
            continue;
        };
        opened += 1;
        for at in [40_000, 0] {
            for _ in 0..80 {
                if !matches!(song.next_chunk(), Ok(Some(_))) {
                    break;
                }
            }
            let _ = song.seek(at + below(1000) as u64);
        }
    }
    println!("{count} files, {opened} opened");
    assert!(opened > 0);
}
