//! Runs a helper process for a `Client`: starts it, moves the bytes through its pipes without blocking, and
//! replaces it when it fails. There is no `poll` yet, so the program calls `pump` from a timer while `busy`.
//!
//! The process and the files are reached through traits, so that all of this is tested on the host. In MeoOS
//! a `Helper` is a `c3apps::process::Child` with both pipes set to non-blocking.

use crate::client::{Client, Key};
use crate::protocol::Kind;
use alloc::vec::Vec;

/// What a read or write on a pipe did.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Io {
    /// So many bytes. 0 from `read` is the end: the helper is gone.
    Moved(usize),
    /// Nothing now; try later.
    WouldBlock,
    Broken,
}

/// A running helper.
pub trait Helper {
    fn write(&mut self, data: &[u8]) -> Io;
    fn read(&mut self, buf: &mut [u8]) -> Io;
    /// Kill the process and wait for it, so that it does not keep one of the caller's places for children.
    fn end(&mut self);
}

pub trait Spawn {
    type Helper: Helper;
    /// None when it cannot be started now.
    fn spawn(&mut self) -> Option<Self::Helper>;
}

/// The files that previews are made of.
pub trait Files {
    /// The whole of a picture file, for its preview or its details. None when it cannot be read or changed while it was read.
    fn load(&mut self, key: &Key) -> Option<Vec<u8>>;
    /// Open a media file and give its size. It stays open for `read` until the next `open`.
    fn open(&mut self, key: &Key) -> Option<u64>;
    /// Read from the open media file, filling `buf` unless the file ends.
    fn read(&mut self, pos: u64, buf: &mut [u8]) -> Option<usize>;
}

/// Most bytes moved in one `pump`, so that the window keeps answering.
const BUDGET: usize = 4 << 20;
const CHUNK: usize = 16 << 10;

pub struct Driver<S: Spawn> {
    pub client: Client,
    spawn: S,
    helper: Option<S::Helper>,
    buf: Vec<u8>,
}

impl<S: Spawn> Driver<S> {
    pub fn new(client: Client, spawn: S) -> Driver<S> {
        Driver { client, spawn, helper: None, buf: alloc::vec![0; CHUNK] }
    }

    /// True while there is something left to do: keep the timer running.
    pub fn busy(&self) -> bool {
        self.client.busy()
    }

    /// End the helper, for a program that will not need previews for a while.
    pub fn stop(&mut self) {
        self.client.failed();
        self.restart();
    }

    /// Do what can be done without waiting. True when a preview was finished: draw again. At most one file
    /// is loaded or opened in a call.
    pub fn pump(&mut self, now: u64, files: &mut impl Files) -> bool {
        let before = self.client.finished();
        if self.client.tick(now) {
            self.restart();
        }
        self.start(now, files);
        let mut moved = 0;
        while moved < BUDGET {
            let step = self.send() + self.answer(files) + self.receive();
            if step == 0 {
                break;
            }
            moved += step;
        }
        self.client.finished() != before
    }

    fn start(&mut self, now: u64, files: &mut impl Files) {
        let Some(key) = self.client.next_load().cloned() else {
            return;
        };
        match key.kind {
            Kind::Picture | Kind::Details => match files.load(&key) {
                Some(data) => self.client.load(&data, now),
                None => self.client.unreadable(),
            },
            Kind::Media => match files.open(&key) {
                Some(len) => self.client.open(len, now),
                None => self.client.unreadable(),
            },
        }
    }

    /// Each of the three steps returns how many bytes it moved.
    fn send(&mut self) -> usize {
        if self.client.output().is_empty() {
            return 0;
        }
        if self.helper.is_none() {
            // When it cannot be started, the request stays and its time limit ends it.
            self.helper = self.spawn.spawn();
        }
        let Some(h) = &mut self.helper else { return 0 };
        let out = self.client.output();
        match h.write(&out[..out.len().min(CHUNK)]) {
            Io::Moved(n) => {
                self.client.wrote(n);
                n
            }
            Io::WouldBlock => 0,
            Io::Broken => {
                self.lost();
                0
            }
        }
    }

    fn answer(&mut self, files: &mut impl Files) -> usize {
        let Some((pos, len)) = self.client.next_read() else {
            return 0;
        };
        let mut data = Vec::new();
        if data.try_reserve_exact(len).is_ok() {
            data.resize(len, 0);
            if let Some(n) = files.read(pos, &mut data) {
                self.client.read(&data[..n.min(len)]);
                return n.max(1);
            }
        }
        self.client.read_failed();
        1
    }

    fn receive(&mut self) -> usize {
        let Some(h) = &mut self.helper else { return 0 };
        match h.read(&mut self.buf) {
            Io::WouldBlock => 0,
            Io::Moved(0) | Io::Broken => {
                self.lost();
                0
            }
            Io::Moved(n) => {
                let n = n.min(self.buf.len());
                if self.client.received(&self.buf[..n]) {
                    self.restart();
                }
                n
            }
        }
    }

    /// The helper is gone by itself: the request under way fails.
    fn lost(&mut self) {
        self.client.failed();
        self.restart();
    }

    /// End the process; the next request starts a new one.
    fn restart(&mut self) {
        if let Some(mut h) = self.helper.take() {
            h.end();
        }
    }
}

impl<S: Spawn> Drop for Driver<S> {
    fn drop(&mut self) {
        self.restart();
    }
}
