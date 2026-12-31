//! Client and helper joined by channels, the helper on its own thread, as in the tests of `thumbs`.

use c3pixel::png_dec::{Packed, Unzip};
use std::sync::mpsc::{channel, Receiver, Sender};
use std::thread;
use thumbs::server::{serve_media, Pipes};
use thumbs::{Client, Failure, Key, Kind, State};
use video_thumbs::handle;

const AV1: &[u8] = include_bytes!("../../videodec/tests/data/av1.webm");
const VP9: &[u8] = include_bytes!("../../videodec/tests/data/vp9.webm");
const VP8: &[u8] = include_bytes!("../../videodec/tests/data/vp8.webm");
const H264: &[u8] = include_bytes!("../../c3container/tests/data/plain.mp4");
/// VP9 pictures of 64x48 in blue with a red cover of 40x20 (a JPEG file), made with FFmpeg.
const COVER: &[u8] = include_bytes!("data/cover.mp4");

struct Ends {
    rx: Receiver<Vec<u8>>,
    tx: Sender<Vec<u8>>,
    pending: Vec<u8>,
}

impl Pipes for Ends {
    fn read(&mut self, buf: &mut [u8]) -> usize {
        if self.pending.is_empty() {
            self.pending = self.rx.recv().unwrap_or_default();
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

/// None of the covers here is a PNG file.
struct NoPng;

impl Unzip for NoPng {
    fn read(&mut self, _: &mut [u8]) -> Option<usize> {
        None
    }
}

fn no_png<'a>(_: Packed<'a>) -> Box<dyn Unzip + 'a> {
    Box::new(NoPng)
}

/// A client, and the one helper that serves all its requests.
struct Pair {
    client: Client,
    to: Sender<Vec<u8>>,
    from: Receiver<Vec<u8>>,
    count: u64,
}

impl Pair {
    fn new() -> Pair {
        let (to, rx) = channel();
        let (tx, from) = channel();
        thread::spawn(move || {
            serve_media(&mut Ends { rx, tx, pending: Vec::new() }, |file, side| handle(file, side, no_png));
        });
        Pair { client: Client::new(1 << 20), to, from, count: 0 }
    }

    /// Run one request to its end. After `good` reads all others fail. A helper that has stopped, or that the client
    /// wants to restart, fails the test.
    fn ask(&mut self, file: &[u8], max_side: u16, good: usize) -> Key {
        self.count += 1;
        let key = Key { path: "a".into(), size: self.count, stamp: 0, max_side, kind: Kind::Media };
        let c = &mut self.client;
        c.want([key.clone()]);
        assert_eq!(c.next_load(), Some(&key));
        c.open(file.len() as u64, 0);
        let mut reads = 0;
        while c.get(&key) == State::Waiting {
            if let Some((pos, len)) = c.next_read() {
                if reads < good {
                    c.read(&file[pos as usize..pos as usize + len]);
                } else {
                    c.read_failed();
                }
                reads += 1;
            } else if !c.output().is_empty() {
                let bytes = c.output().to_vec();
                c.wrote(bytes.len());
                self.to.send(bytes).unwrap();
            } else {
                assert!(!c.received(&self.from.recv().expect("the helper stopped")), "a reply that breaks the rules");
            }
        }
        key
    }

    fn duration(&self, key: &Key) -> Option<u64> {
        self.client.media(key).unwrap().duration
    }

    fn assert_works(&mut self) {
        let key = self.ask(VP9, 32, usize::MAX);
        assert!(matches!(self.client.get(&key), State::Ready { original: (96, 64), .. }));
    }
}

#[test]
fn a_frame_with_size_and_length() {
    let mut pair = Pair::new();
    for file in [VP9, AV1, VP8] {
        let key = pair.ask(file, 32, usize::MAX);
        let State::Ready { picture, original } = pair.client.get(&key) else { panic!() };
        assert_eq!((picture.width(), picture.height(), picture.alpha, original), (32, 21, false, (96, 64)));
        assert!(picture.image.pixels().iter().any(|p| *p != picture.image.pixels()[0]), "one colour");
        assert_eq!(pair.duration(&key), Some(1_200_000));
    }
}

#[test]
fn without_a_decoder_size_and_length_are_still_told() {
    let mut pair = Pair::new();
    let key = pair.ask(H264, 32, usize::MAX);
    assert_eq!(pair.client.get(&key), State::Failed(Failure::NoDecoder));
    assert!((1_990_000..2_100_000).contains(&pair.duration(&key).unwrap()));
    assert_eq!(pair.client.original(&key), Some((64, 48)));
}

#[test]
fn no_picture_when_none_is_wanted() {
    let mut pair = Pair::new();
    for file in [VP9, H264, COVER] {
        let key = pair.ask(file, 0, usize::MAX);
        assert_eq!(pair.client.get(&key), State::NoPicture);
        assert!(pair.duration(&key).is_some());
    }
}

#[test]
fn a_cover_goes_before_a_frame() {
    let mut pair = Pair::new();
    let key = pair.ask(COVER, 20, usize::MAX);
    let State::Ready { picture, original } = pair.client.get(&key) else { panic!() };
    assert_eq!((picture.width(), picture.height()), (20, 10));
    assert_eq!(original, (64, 48), "the size of the video, not of its cover");
    for p in picture.image.pixels() {
        assert!(p >> 16 & 0xFF > 200 && p & 0xFF < 60, "{p:06x} is not red");
    }
}

#[test]
fn other_files_and_reads_that_fail() {
    let mut pair = Pair::new();
    let key = pair.ask(b"just some text, not a video", 32, usize::MAX);
    assert_eq!(pair.client.get(&key), State::Failed(Failure::Unsupported));
    let key = pair.ask(b"", 32, usize::MAX);
    assert_eq!(pair.client.get(&key), State::Failed(Failure::Unsupported));
    let key = pair.ask(VP9, 32, 0);
    assert_eq!(pair.client.get(&key), State::Failed(Failure::Invalid));
    pair.assert_works();
}

#[test]
fn damaged_files_do_not_stop_the_helper() {
    let mut pair = Pair::new();
    let files = [VP9, AV1, VP8, H264, COVER];
    let mut n = 1u64;
    let mut failed = 0;
    for i in 0..200 {
        let mut file = files[i % files.len()].to_vec();
        n = n.wrapping_mul(0x5851_F42D_4C95_7F2D).wrapping_add(0x1405_7B7E_F767_814F);
        // half of the time in the headers, where the sizes are
        let within = if n >> 63 == 0 { file.len().min(600) } else { file.len() };
        for shift in [8, 20, 32, 44] {
            let at = (n >> shift) as usize % within;
            file[at] = (n >> (shift + 7)) as u8;
        }
        if n >> 60 & 7 == 0 {
            file.truncate((n >> 16) as usize % file.len());
        }
        let key = pair.ask(&file, 40, usize::MAX);
        failed += usize::from(matches!(pair.client.get(&key), State::Failed(_)));
    }
    assert!((41..200).contains(&failed), "{failed} failed: the damage does too little or too much");
    pair.assert_works();
}
