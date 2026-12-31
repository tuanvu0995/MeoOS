//! The driver against helpers that run in memory behind pipes that take a few bytes at a time and often have
//! nothing to give.

use std::cell::RefCell;
use std::collections::VecDeque;
use std::rc::Rc;
use thumbs::driver::{Driver, Files, Helper, Io, Spawn};
use thumbs::protocol::{Request, REQUEST_LEN};
use thumbs::server::{serve, Pipes};
use thumbs::{Client, Failure, Key, Kind, State};

#[derive(Default)]
struct Log {
    spawned: u32,
    ended: u32,
}

/// What a helper does with a whole request.
#[derive(Clone, Copy, PartialEq)]
enum Mood {
    Good,
    /// Ends at its first request.
    Dies,
    /// Takes the request and says nothing.
    Hangs,
}

struct Fake {
    log: Rc<RefCell<Log>>,
    mood: Mood,
    input: Vec<u8>,
    output: VecDeque<u8>,
    turn: u32,
    dead: bool,
}

struct Once<'a> {
    input: &'a [u8],
    output: &'a mut VecDeque<u8>,
}

impl Pipes for Once<'_> {
    fn read(&mut self, buf: &mut [u8]) -> usize {
        let n = buf.len().min(self.input.len());
        buf[..n].copy_from_slice(&self.input[..n]);
        self.input = &self.input[n..];
        n
    }

    fn write(&mut self, data: &[u8]) -> bool {
        self.output.extend(data);
        true
    }
}

fn no_png(_: c3pixel::png_dec::Packed<'_>) -> Box<dyn c3pixel::png_dec::Unzip + '_> {
    panic!("no PNG here")
}

impl Helper for Fake {
    fn write(&mut self, data: &[u8]) -> Io {
        self.turn += 1;
        if self.dead {
            return Io::Broken;
        }
        if self.turn.is_multiple_of(3) {
            return Io::WouldBlock;
        }
        let n = data.len().min(100);
        self.input.extend_from_slice(&data[..n]);
        let head = self.input.first_chunk::<REQUEST_LEN>().and_then(Request::decode);
        if head.is_some_and(|q| self.input.len() == REQUEST_LEN + q.len as usize) {
            match self.mood {
                Mood::Good => serve(&mut Once { input: &self.input, output: &mut self.output }, no_png),
                Mood::Dies => self.dead = true,
                Mood::Hangs => {}
            }
            self.input.clear();
        }
        Io::Moved(n)
    }

    fn read(&mut self, buf: &mut [u8]) -> Io {
        self.turn += 1;
        if self.dead {
            return Io::Moved(0);
        }
        if self.output.is_empty() || self.turn.is_multiple_of(4) {
            return Io::WouldBlock;
        }
        let n = buf.len().min(self.output.len()).min(33);
        buf.iter_mut().zip(self.output.drain(..n)).for_each(|(b, v)| *b = v);
        Io::Moved(n)
    }

    fn end(&mut self) {
        self.log.borrow_mut().ended += 1;
    }
}

struct Fakes {
    log: Rc<RefCell<Log>>,
    /// One for each helper in turn; the last one stays.
    moods: Vec<Mood>,
    refuse: bool,
}

impl Spawn for Fakes {
    type Helper = Fake;

    fn spawn(&mut self) -> Option<Fake> {
        if self.refuse {
            return None;
        }
        self.log.borrow_mut().spawned += 1;
        let mood = if self.moods.len() > 1 { self.moods.remove(0) } else { self.moods[0] };
        let log = self.log.clone();
        Some(Fake { log, mood, input: Vec::new(), output: VecDeque::new(), turn: 0, dead: false })
    }
}

struct Folder;

impl Files for Folder {
    fn load(&mut self, key: &Key) -> Option<Vec<u8>> {
        let path = format!("{}/../c3pixel/tests/fixtures/pictures/{}", env!("CARGO_MANIFEST_DIR"), key.path);
        std::fs::read(path).ok()
    }

    fn open(&mut self, _: &Key) -> Option<u64> {
        None
    }

    fn read(&mut self, _: u64, _: &mut [u8]) -> Option<usize> {
        None
    }
}

fn key(path: &str) -> Key {
    Key { path: path.into(), size: 1, stamp: 0, max_side: 8, kind: Kind::Picture }
}

fn driver(moods: &[Mood]) -> (Driver<Fakes>, Rc<RefCell<Log>>) {
    let log = Rc::new(RefCell::new(Log::default()));
    let fakes = Fakes { log: log.clone(), moods: moods.to_vec(), refuse: false };
    (Driver::new(Client::new(1 << 20), fakes), log)
}

/// Pump on a timer of 10 ms until there is nothing left, and return the time it took.
fn run(d: &mut Driver<Fakes>) -> u64 {
    let mut now = 0;
    while d.busy() {
        d.pump(now, &mut Folder);
        now += 10;
        assert!(now < 100_000);
    }
    now
}

#[test]
fn one_helper_makes_every_preview() {
    let (mut d, log) = driver(&[Mood::Good]);
    d.client.want([key("rgb.bmp"), key("missing"), key("turned.jpg")]);
    run(&mut d);
    assert!(matches!(d.client.get(&key("rgb.bmp")), State::Ready { .. }));
    assert_eq!(d.client.get(&key("missing")), State::Failed(Failure::Unreadable));
    assert!(matches!(d.client.get(&key("turned.jpg")), State::Ready { .. }));
    assert_eq!((log.borrow().spawned, log.borrow().ended), (1, 0));
    drop(d);
    assert_eq!(log.borrow().ended, 1);
}

#[test]
fn a_helper_that_dies_or_hangs_is_replaced() {
    for mood in [Mood::Dies, Mood::Hangs] {
        let (mut d, log) = driver(&[mood, Mood::Good]);
        d.client.want([key("rgb.bmp"), key("palette.gif")]);
        run(&mut d);
        assert_eq!(d.client.get(&key("rgb.bmp")), State::Failed(Failure::Helper));
        assert!(matches!(d.client.get(&key("palette.gif")), State::Ready { .. }));
        assert_eq!((log.borrow().spawned, log.borrow().ended), (2, 1));
    }
}

#[test]
fn a_helper_that_cannot_be_started_gives_up_in_time() {
    let log = Rc::new(RefCell::new(Log::default()));
    let fakes = Fakes { log, moods: vec![Mood::Good], refuse: true };
    let mut d = Driver::new(Client::new(1 << 20), fakes);
    d.client.want([key("rgb.bmp")]);
    assert!((5000..5100).contains(&run(&mut d)));
    assert_eq!(d.client.get(&key("rgb.bmp")), State::Failed(Failure::Helper));
}
