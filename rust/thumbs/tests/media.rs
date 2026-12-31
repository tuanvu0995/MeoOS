//! Client and a media helper joined by channels, the helper on its own thread: ranges, limits and replies.

use std::sync::mpsc::{channel, Receiver, Sender};
use std::thread;
use thumbs::protocol::{Read, Reply, REQUEST_LEN, TEXT_MAX};
use thumbs::server::{serve_media, Answer, Pipes, ReadError};
use thumbs::{Client, Failure, Key, Kind, Media, State};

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

fn key(path: &str, max_side: u16) -> Key {
    Key { path: path.into(), size: 1, stamp: 0, max_side, kind: Kind::Media }
}

/// A "song": the first 4 bytes say where the title is and how long it is.
fn handle(file: &mut thumbs::server::File<'_, Ends>, max_side: u16) -> Answer {
    let mut head = [0; 4];
    if file.read_at(0, &mut head) != Ok(4) {
        return Answer { failure: Some(Failure::Invalid), ..Answer::default() };
    }
    let at = u64::from(u16::from_le_bytes([head[0], head[1]]));
    let mut title = vec![0; usize::from(u16::from_le_bytes([head[2], head[3]]))];
    let n = match file.read_at(at, &mut title) {
        Ok(n) => n,
        Err(ReadError) => return Answer { failure: Some(Failure::Invalid), ..Answer::default() },
    };
    title.truncate(n);
    let media = Media {
        duration: Some(1_000_000),
        cover: 7,
        title: String::from_utf8_lossy(&title).into_owned(),
        artist: "a".repeat(2000),
        album: String::new(),
    };
    let px = c3pixel::Image::from_vec(vec![0x123456; 4], 2, 2).unwrap();
    let picture = (max_side > 0).then(|| thumbs::Picture::opaque(px));
    Answer { picture, original: (2, 2), media, ..Answer::default() }
}

fn start() -> (Sender<Vec<u8>>, Receiver<Vec<u8>>) {
    let (to_helper, rx) = channel();
    let (tx, from_helper) = channel();
    thread::spawn(move || serve_media(&mut Ends { rx, tx, pending: Vec::new() }, handle));
    (to_helper, from_helper)
}

/// Run one request to its end. Returns the ranges that were read.
fn run(c: &mut Client, file: &[u8], helper: &(Sender<Vec<u8>>, Receiver<Vec<u8>>)) -> Vec<(u64, usize)> {
    let k = c.next_load().unwrap().clone();
    c.open(file.len() as u64, 0);
    let mut ranges = Vec::new();
    while c.get(&k) == State::Waiting {
        if let Some((pos, len)) = c.next_read() {
            ranges.push((pos, len));
            c.read(&file[pos as usize..pos as usize + len]);
        }
        if !c.output().is_empty() {
            let bytes = c.output().to_vec();
            c.wrote(bytes.len());
            helper.0.send(bytes).unwrap();
        } else if c.next_read().is_none() {
            assert!(!c.received(&helper.1.recv().unwrap()));
        }
    }
    ranges
}

fn song(title: &str) -> Vec<u8> {
    let mut file = vec![100, 0, title.len() as u8, 0];
    file.resize(100, 0);
    file.extend_from_slice(title.as_bytes());
    file
}

#[test]
fn a_song_is_read_in_ranges_and_answered() {
    let helper = start();
    let mut c = Client::new(1 << 20);
    let (with, without) = (key("a", 8), key("b", 0));
    c.want([with.clone(), without.clone()]);
    assert_eq!(run(&mut c, &song("Đàn"), &helper), [(0, 4), (100, 5)]);
    run(&mut c, &song("Two"), &helper);
    assert!(matches!(c.get(&with), State::Ready { original: (2, 2), .. }));
    assert_eq!(c.get(&without), State::NoPicture);
    let m = c.media(&with).unwrap();
    assert_eq!((m.title.as_str(), m.duration, m.cover), ("Đàn", Some(1_000_000), 7));
    assert_eq!(m.artist.len(), TEXT_MAX, "cut");
}

#[test]
fn size_and_length_stay_after_a_failure() {
    let mut c = Client::new(1 << 20);
    let k = key("a", 8);
    c.want([k.clone()]);
    c.next_load();
    c.open(10, 0);
    let id = u32::from_le_bytes(c.output()[2..6].try_into().unwrap());
    c.wrote(REQUEST_LEN);
    let (status, original) = (Failure::NoDecoder as u8, (1920, 1080));
    let reply = Reply { id, status, alpha: false, original, size: (0, 0), duration: 5, cover: 0, texts: [0; 3] };
    assert!(!c.received(&reply.encode()));
    assert_eq!(c.get(&k), State::Failed(Failure::NoDecoder));
    assert_eq!((c.original(&k), c.media(&k).unwrap().duration), (Some((1920, 1080)), Some(5)));
    assert_eq!(c.original(&key("b", 8)), None);
}

#[test]
fn ranges_stop_at_the_end_of_the_file() {
    let helper = start();
    let mut c = Client::new(1 << 20);
    c.want([key("a", 0), key("b", 0)]);
    // The title is said to be longer than what is there.
    let mut file = song("abc");
    file[2] = 50;
    assert_eq!(run(&mut c, &file, &helper), [(0, 4), (100, 3)]);
    assert_eq!(c.media(&key("a", 0)).unwrap().title, "abc");
    // Too short for the head.
    assert_eq!(run(&mut c, &[1, 2], &helper), [(0, 2)]);
    assert_eq!(c.get(&key("b", 0)), State::Failed(Failure::Invalid));
}

#[test]
fn a_range_that_cannot_be_read() {
    let helper = start();
    let mut c = Client::new(1 << 20);
    let k = key("a", 0);
    c.want([k.clone()]);
    c.next_load();
    c.open(100, 0);
    while c.get(&k) == State::Waiting {
        if !c.output().is_empty() {
            let bytes = c.output().to_vec();
            c.wrote(bytes.len());
            helper.0.send(bytes).unwrap();
        } else if c.next_read().is_some() {
            c.read_failed();
        } else {
            assert!(!c.received(&helper.1.recv().unwrap()));
        }
    }
    assert_eq!(c.get(&k), State::Failed(Failure::Invalid));
}

/// A client that has sent a media request, and the request's id.
fn opened(len: u64) -> (Client, u32) {
    let mut c = Client::new(1 << 20);
    c.want([key("a", 0)]);
    c.next_load();
    c.open(len, 0);
    let id = u32::from_le_bytes(c.output()[2..6].try_into().unwrap());
    assert_eq!(c.output().len(), REQUEST_LEN);
    c.wrote(REQUEST_LEN);
    (c, id)
}

#[test]
fn a_helper_gets_no_more_than_its_total() {
    let (mut c, id) = opened(u64::MAX);
    let data = vec![0; 1 << 20];
    let mut given = 0u64;
    for n in 0..80 {
        assert!(!c.received(&Read { id, pos: n << 20, len: 1 << 20 }.encode()));
        if let Some((_, len)) = c.next_read() {
            given += len as u64;
            c.read(&data[..len]);
        }
        c.wrote(c.output().len());
    }
    assert_eq!(given, 64 << 20);
}

#[test]
fn reads_that_break_the_rules_restart_the_helper() {
    let bad: [fn(u32) -> Read; 2] =
        [|id| Read { id: id + 1, pos: 0, len: 1 }, |id| Read { id, pos: 0, len: (1 << 20) + 1 }];
    for read in bad {
        let (mut c, id) = opened(10);
        assert!(c.received(&read(id).encode()));
        assert_eq!(c.get(&key("a", 0)), State::Failed(Failure::Helper));
    }
    // A second question before the first is answered.
    let (mut c, id) = opened(10);
    let q = Read { id, pos: 0, len: 1 }.encode();
    assert!(!c.received(&q));
    assert!(c.received(&q));
    // Questions about nothing, for ever.
    let (mut c, id) = opened(10);
    let past = Read { id, pos: 99, len: 1 }.encode();
    let stopped = (0..100_000).any(|_| {
        let stop = c.received(&past);
        c.wrote(c.output().len());
        stop
    });
    assert!(stopped);
    let (mut c, _) = opened(10);
    assert!(!c.tick(0));
    assert!(!c.tick(19_999));
    assert!(c.tick(20_000));
    // A helper that keeps moving is stopped all the same.
    let (mut c, id) = opened(10);
    let q = Read { id, pos: 99, len: 1 }.encode();
    let stopped_at = (0..100u64).map(|n| n * 1000).find(|now| {
        let late = c.tick(*now);
        if !late {
            assert!(!c.received(&q));
            c.wrote(c.output().len());
        }
        late
    });
    assert_eq!(stopped_at, Some(60_000));
}
