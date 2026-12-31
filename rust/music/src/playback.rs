//! What plays: the queue of `musiccore` driving the engine, the session that survives the app, and the counting of
//! plays.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

use musiccore::history::counts_as_played;
use musiccore::library::SongId;
use musiccore::queue::{Queue, Repeat};
use musiccore::session::Session;
use meokit::{settings, sys};
use songfile::Song;

use super::catalog::{self, Catalog};
use super::engine::{Engine, Event, Feed};
use super::source::open_song;

/// A song that starts this far in goes back to its start on "previous".
const RESTART_MS: u64 = 3000;
/// How often the session is written while a song plays.
const SAVE_MS: u32 = 10_000;

pub struct Playback {
    pub engine: Engine,
    pub queue: Queue,
    /// 0..=100.
    pub volume: u8,
    /// Why nothing is heard, when playing was asked for.
    pub problem: Option<&'static str>,
    /// Where a restored song starts when play is pressed.
    resume_ms: u64,
    token: u32,
    /// Milliseconds of the current song that were heard, and whether it has been counted.
    heard_ms: u64,
    last_ms: u64,
    counted: bool,
    saved_at: u32,
    events: Vec<Event>,
    /// A session whose songs the library does not know: it is kept, and the file not written, until it does.
    waiting: Option<Vec<u8>>,
}

struct Next<'a> {
    catalog: &'a Catalog,
    queue: &'a Queue,
    token: u32,
}

impl Feed for Next<'_> {
    fn following(&mut self) -> Option<(u32, Song)> {
        let id = self.queue.following()?;
        let song = open_song(&self.catalog.songs().path(id)).ok()?;
        Some((self.token.wrapping_add(1), song))
    }
}

impl Playback {
    pub fn open(catalog: &Catalog) -> Playback {
        let seed = meokit::random::bytes::<8>().map_or(u64::from(sys::now_ms()), u64::from_le_bytes);
        let data = catalog::load(&format!("{}/session", catalog.data));
        // an empty library says nothing about which songs are gone
        let waiting = data.clone().filter(|_| catalog.songs().is_empty());
        let session = data.map_or_else(|| Session::new(seed), |d| Session::load(&d, catalog.songs(), seed));
        let mut engine = Engine::new();
        engine.set_volume(session.volume);
        Playback {
            engine,
            queue: session.queue,
            volume: session.volume,
            problem: None,
            resume_ms: u64::from(session.position_ms),
            token: 0,
            heard_ms: 0,
            last_ms: 0,
            counted: false,
            saved_at: 0,
            events: Vec::new(),
            waiting,
        }
    }

    pub fn current(&self) -> Option<SongId> {
        self.queue.current()
    }

    pub fn playing(&self) -> bool {
        self.engine.is_playing()
    }

    /// Place and length of the current song in milliseconds.
    pub fn position(&self, catalog: &Catalog) -> (u64, u64) {
        if self.engine.is_active() {
            return self.engine.position_ms();
        }
        let length = self.current().map_or(0, |id| u64::from(catalog.songs().song(id).duration_ms));
        (self.resume_ms.min(length), length)
    }

    pub fn save(&mut self, catalog: &Catalog) {
        // ids of the queue belong to the finished library; a session that waits is not written over
        if catalog.scanning() || self.waiting.is_some() {
            return;
        }
        // before the queue is lent to the session: the place belongs to its current song
        let position = self.position(catalog).0;
        let mut session = Session::new(1);
        session.queue = core::mem::replace(&mut self.queue, Queue::new(1));
        session.volume = self.volume;
        session.position_ms = u32::try_from(position).unwrap_or(0);
        let text = session.save(catalog.songs());
        self.queue = session.queue;
        let _ = catalog::save(&format!("{}/session", catalog.data), &text);
        self.saved_at = sys::now_ms();
    }

    /// Opens the current song of the queue and plays it from `from_ms`; songs that cannot be opened are passed.
    fn start(&mut self, catalog: &Catalog, from_ms: u64) {
        self.problem = None;
        for _ in 0..50 {
            let Some(id) = self.queue.current() else { break };
            let path = catalog.songs().path(id);
            if !meokit::fs::exists(&path) {
                // a drive that is away: the queue stays as it is
                self.engine.stop();
                self.problem = Some("Not found");
                self.resume_ms = from_ms;
                return;
            }
            if let Ok(song) = open_song(&path) {
                self.token = self.token.wrapping_add(1);
                self.begin_count(from_ms);
                if let Err(e) = self.engine.play(self.token, song, from_ms) {
                    self.engine.stop();
                    self.problem = Some(match e {
                        c3audio::Error::NoDevice => "No sound device",
                        _ => "Can't play",
                    });
                    self.resume_ms = from_ms;
                }
                return;
            }
            if self.queue.advance(false).is_none() {
                break;
            }
        }
        self.engine.stop();
    }

    fn begin_count(&mut self, from_ms: u64) {
        self.heard_ms = 0;
        self.last_ms = from_ms;
        self.counted = false;
    }

    /// Plays this list from `at`; without one, shuffle chooses the first song.
    pub fn play_list(&mut self, catalog: &Catalog, songs: &[SongId], at: Option<usize>) {
        self.queue.play(songs, at);
        self.resume_ms = 0;
        self.start(catalog, 0);
    }

    pub fn toggle(&mut self, catalog: &Catalog) {
        if self.engine.is_playing() {
            self.engine.pause();
            self.save(catalog);
        } else if self.engine.is_active() {
            self.engine.resume();
        } else if self.current().is_some() {
            self.start(catalog, self.resume_ms);
        }
    }

    pub fn next(&mut self, catalog: &Catalog) {
        if self.queue.advance(false).is_some() {
            self.resume_ms = 0;
            self.start(catalog, 0);
        } else {
            self.engine.stop();
        }
    }

    pub fn previous(&mut self, catalog: &Catalog) {
        if self.position(catalog).0 < RESTART_MS {
            self.queue.back();
        }
        self.resume_ms = 0;
        if self.current().is_some() {
            self.start(catalog, 0);
        }
    }

    pub fn skip_to(&mut self, catalog: &Catalog, upcoming: usize) {
        self.queue.skip_to(upcoming);
        self.resume_ms = 0;
        self.start(catalog, 0);
    }

    pub fn seek(&mut self, catalog: &Catalog, ms: u64) {
        if self.engine.is_active() {
            self.engine.seek(ms);
            self.last_ms = ms;
        } else {
            self.resume_ms = ms.min(self.position(catalog).1);
        }
    }

    pub fn set_volume(&mut self, percent: u8) {
        self.volume = percent.min(100);
        self.engine.set_volume(self.volume);
    }

    pub fn set_shuffle(&mut self, on: bool) {
        self.queue.set_shuffle(on);
    }

    /// Off, all, one, off.
    pub fn next_repeat(&mut self) {
        self.queue.set_repeat(match self.queue.repeat() {
            Repeat::Off => Repeat::All,
            Repeat::All => Repeat::One,
            Repeat::One => Repeat::Off,
        });
    }

    /// The library was made again: the queue's songs are found again by their paths.
    pub fn renew(&mut self, paths: &[String], catalog: &Catalog) {
        let library = catalog.songs();
        self.queue.renew(|id| match id {
            // a file played from outside the library becomes its song once the scan has found it
            SongId::LOOSE => Some(library.find(&library.path(id)).unwrap_or(id)),
            _ => paths.get(id.0 as usize).and_then(|p| library.find(p)),
        });
        if library.is_empty() {
            return;
        }
        if let Some(data) = self.waiting.take() {
            // unless something was started in the meantime
            if self.current().is_none() {
                let session = Session::load(&data, library, 1);
                self.queue = session.queue;
                self.resume_ms = u64::from(session.position_ms);
                self.set_volume(session.volume);
            }
        }
    }

    fn count(&mut self, catalog: &mut Catalog) {
        let (at, length) = self.engine.position_ms();
        // only what was heard counts, not what was jumped over
        if at > self.last_ms && at - self.last_ms < 2000 {
            self.heard_ms += at - self.last_ms;
        }
        self.last_ms = at;
        if !self.counted && counts_as_played(self.heard_ms, length) {
            // a file outside the library is not counted
            if let Some(id) = self.current().filter(|&id| id != SongId::LOOSE) {
                let path = catalog.songs().path(id);
                catalog.history.played(&path, i64::from(settings::now_utc()));
                catalog.save_history();
                self.counted = true;
            }
        }
    }

    /// Feeds the sound stream. Returns when to call again; `None` while nothing plays.
    pub fn pump(&mut self, catalog: &mut Catalog) -> Option<u32> {
        if !self.playing() {
            return None;
        }
        self.count(catalog);
        let mut events = core::mem::take(&mut self.events);
        let mut feed = Next { catalog, queue: &self.queue, token: self.token };
        let wait = self.engine.pump(&mut feed, &mut events);
        for event in events.drain(..) {
            match event {
                Event::Began(token) => {
                    self.token = token;
                    self.queue.advance(true);
                    self.begin_count(0);
                }
                Event::Broken(_) => self.problem = Some("Can't play"),
                Event::Finished => {
                    // the end of the list, or a next song that could not be opened ahead
                    self.resume_ms = 0;
                    if self.queue.following().is_some() && self.queue.advance(true).is_some() {
                        self.start(catalog, 0);
                    } else {
                        self.save(catalog);
                    }
                }
            }
        }
        self.events = events;
        if sys::now_ms().wrapping_sub(self.saved_at) >= SAVE_MS {
            self.save(catalog);
        }
        if self.playing() {
            wait.or(Some(10))
        } else {
            None
        }
    }
}
