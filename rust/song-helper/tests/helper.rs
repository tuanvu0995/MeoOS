//! `thumbs::Client` and the helper on its own thread, joined by channels in place of the pipes.
use std::sync::mpsc::{channel, Receiver, Sender};
use std::sync::Mutex;
use std::thread::{self, JoinHandle};

use c3pixel::png_dec::{Packed, Unzip};
use thumbs::server::Pipes;
use thumbs::{Client, Failure, Key, Kind, Media, State};

struct Ends {
    rx: Mutex<Receiver<Vec<u8>>>,
    tx: Sender<Vec<u8>>,
    pending: Vec<u8>,
}

impl Pipes for Ends {
    fn read(&mut self, buf: &mut [u8]) -> usize {
        if self.pending.is_empty() {
            self.pending = self.rx.lock().unwrap().recv().unwrap_or_default();
        }
        let n = buf.len().min(self.pending.len());
        buf[..n].copy_from_slice(&self.pending[..n]);
        self.pending.drain(..n);
        n
    }

    fn write(&mut self, data: &[u8]) -> bool {
        self.tx.send(data.to_vec()).is_ok()
    }
}

struct Whole(Vec<u8>, usize);

impl Unzip for Whole {
    fn read(&mut self, out: &mut [u8]) -> Option<usize> {
        let n = out.len().min(self.0.len() - self.1);
        out[..n].copy_from_slice(&self.0[self.1..self.1 + n]);
        self.1 += n;
        Some(n)
    }
}

fn unzip<'a>(mut packed: Packed<'a>) -> Box<dyn Unzip + 'a> {
    let (mut data, mut buf) = (Vec::new(), [0; 4096]);
    loop {
        match packed.read(&mut buf) {
            0 => break,
            n => data.extend_from_slice(&buf[..n]),
        }
    }
    let data = miniz_oxide::inflate::decompress_to_vec_zlib_with_limit(&data, 1 << 24).unwrap_or_else(|e| e.output);
    Box::new(Whole(data, 0))
}

struct Helper {
    to: Sender<Vec<u8>>,
    from: Receiver<Vec<u8>>,
    thread: JoinHandle<()>,
    client: Client,
}

/// What the client knows about a file in the end.
struct Seen {
    media: Media,
    /// Its size and the size of the original, or why there is none.
    picture: Result<Option<[(usize, usize); 2]>, Failure>,
    /// Ranges that were read.
    trips: usize,
}

impl Helper {
    fn start() -> Helper {
        let (to, rx) = channel();
        let (tx, from) = channel();
        let mut ends = Ends {
            rx: Mutex::new(rx),
            tx,
            pending: Vec::new(),
        };
        let thread = thread::spawn(move || song_helper::serve(&mut ends, unzip));
        Helper {
            to,
            from,
            thread,
            client: Client::new(1 << 20),
        }
    }

    /// Ranges behind `readable` fail, as on a bad disk.
    fn ask(&mut self, file: &[u8], max_side: u16, readable: usize) -> Seen {
        let c = &mut self.client;
        c.clear();
        let key = Key {
            path: "a".into(),
            size: 1,
            stamp: 0,
            max_side,
            kind: Kind::Media,
        };
        c.want([key.clone()]);
        c.next_load().unwrap();
        c.open(file.len() as u64, 0);
        let mut trips = 0;
        while c.get(&key) == State::Waiting {
            if let Some((pos, len)) = c.next_read() {
                trips += 1;
                match file
                    .get(pos as usize..pos as usize + len)
                    .filter(|_| pos as usize + len <= readable)
                {
                    Some(range) => c.read(range),
                    None => c.read_failed(),
                }
            }
            if !c.output().is_empty() {
                let bytes = c.output().to_vec();
                c.wrote(bytes.len());
                self.to.send(bytes).unwrap();
            } else if c.next_read().is_none() {
                let bytes = self.from.recv().expect("the helper ended");
                assert!(!c.received(&bytes), "the helper broke the protocol");
            }
        }
        let picture = match c.get(&key) {
            State::Ready { picture, original } => Ok(Some([
                (picture.width(), picture.height()),
                (original.0 as usize, original.1 as usize),
            ])),
            State::NoPicture => Ok(None),
            State::Failed(f) => Err(f),
            State::Waiting => unreachable!(),
        };
        Seen {
            media: c.media(&key).cloned().unwrap_or_default(),
            picture,
            trips,
        }
    }

    fn song(&mut self, file: &[u8], max_side: u16) -> Seen {
        self.ask(file, max_side, usize::MAX)
    }

    fn end(self) {
        drop(self.to);
        self.thread.join().expect("the helper panicked");
    }
}

fn fixture(path: &str) -> Vec<u8> {
    std::fs::read(format!("{}/../{path}", env!("CARGO_MANIFEST_DIR"))).unwrap()
}

fn tagged() -> Vec<u8> {
    fixture("songfile/tests/fixtures/tagged.m4a")
}

fn cover() -> Vec<u8> {
    fixture("audiodec/tests/fixtures/cover.png")
}

/// Sets every PNG signature in the file to nonsense, so that the cover is no picture any more.
fn without_picture(mut file: Vec<u8>) -> Vec<u8> {
    let at = file
        .windows(8)
        .position(|w| w == b"\x89PNG\r\n\x1a\n")
        .expect("a cover");
    file[at..at + 8].fill(b'x');
    file
}

#[test]
fn a_song_gives_texts_length_and_cover() {
    let mut h = Helper::start();
    let original = c3pixel::file::info(&cover()).unwrap().upright_size();
    for name in [
        "songfile/tests/fixtures/tagged.m4a",
        "audiodec/tests/fixtures/tone.mp3",
        "audiodec/tests/fixtures/tone.flac",
    ] {
        let file = fixture(name);
        let seen = h.song(&file, 8);
        let m = &seen.media;
        assert_eq!(
            (m.title.as_str(), m.artist.as_str(), m.album.as_str()),
            ("Đêm trắng", "Mai Harbour", "Paper Boats"),
            "{name}"
        );
        assert!(m.duration.is_some_and(|d| d > 0), "{name}");
        assert_eq!(m.cover, songfile::cover_id(&cover()), "{name}");
        let [size, from] = seen.picture.unwrap().unwrap();
        assert_eq!(
            (size.0.max(size.1), from),
            (8.min(original.0.max(original.1)), original),
            "{name}"
        );
        assert!(seen.trips <= 8, "{name}: {} trips", seen.trips);

        let texts = h.song(&file, 0);
        assert_eq!((texts.media, texts.picture), (seen.media, Ok(None)), "{name}");
    }
    assert_eq!(h.song(&tagged(), 0).media.duration, Some(1_500_000));
    h.end();
}

#[test]
fn a_song_without_a_cover() {
    let mut h = Helper::start();
    let seen = h.song(&fixture("songfile/tests/fixtures/flac.mkv"), 256);
    assert_eq!(
        (seen.picture, seen.media.cover, seen.media.duration),
        (Ok(None), 0, Some(1_500_000))
    );
    h.end();
}

#[test]
fn failures_do_not_stop_the_helper() {
    let mut h = Helper::start();
    // the cover is no picture: the texts are there all the same
    let seen = h.song(&without_picture(tagged()), 256);
    assert!(seen.picture.is_err());
    assert_eq!(seen.media.title, "Đêm trắng");
    assert_eq!(
        h.song(b"just some text, long enough to be looked at", 256).picture,
        Err(Failure::Unsupported)
    );
    assert_eq!(h.song(b"", 256).picture, Err(Failure::Unsupported));
    assert_eq!(
        h.ask(&tagged(), 256, 100).picture,
        Err(Failure::Invalid),
        "the disk fails"
    );
    assert_eq!(h.song(&tagged(), 256).media.title, "Đêm trắng");
    h.end();
}

#[test]
fn damaged_songs() {
    let mut h = Helper::start();
    let mut seed = 0x2545_f491_4f6c_dd1du64;
    let mut random = |below: usize| {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        (seed >> 16) as usize % below
    };
    let files = ["tagged.m4a", "opus.mp4", "flac.mkv"].map(|n| fixture(&format!("songfile/tests/fixtures/{n}")));
    let more =
        ["tone.mp3", "tone.flac", "tone.ogg", "tagged.wav"].map(|n| fixture(&format!("audiodec/tests/fixtures/{n}")));
    let files: Vec<_> = files.into_iter().chain(more).collect();
    let rounds = std::env::var("SONG_HELPER_ROUNDS").map_or(2000, |v| v.parse().unwrap());
    let mut good = 0;
    for _ in 0..rounds {
        let mut file = files[random(files.len())].clone();
        // most of what is read lies near one of the ends
        for _ in 0..1 + random(6) {
            let near = random(file.len()).min(random(file.len())).min(random(file.len()));
            let at = if random(3) == 0 { file.len() - 1 - near } else { near };
            file[at] = random(256) as u8;
        }
        if random(8) == 0 {
            file.truncate(random(file.len()));
        }
        let seen = h.song(&file, 32);
        good += usize::from(seen.picture.is_ok());
    }
    assert!(
        good > rounds / 10,
        "{good} of {rounds} read: the damage is too coarse to test much"
    );
    h.end();
}
