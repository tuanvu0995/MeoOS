//! Favourites and play counts. They belong to the user and are kept by path, apart from the index, which can be
//! thrown away.
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use core::cmp::Reverse;

use hashbrown::HashMap;

use crate::library::{Library, SongId, MAX_SONGS};
use crate::records::{read, Writer};

const KIND: &str = "senos-music-history 1";
/// Length of the lists "Recent" and "Most played".
pub const LIST_LENGTH: usize = 100;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Record {
    pub favourite: bool,
    pub plays: u32,
    /// When it was last played, in seconds since 1970.
    pub last: i64,
}

#[derive(Clone, Debug, Default)]
pub struct History {
    songs: HashMap<String, Record>,
}

/// A song counts as played after half of it or four minutes.
pub fn counts_as_played(heard_ms: u64, duration_ms: u64) -> bool {
    heard_ms >= (duration_ms / 2).min(4 * 60_000) && heard_ms > 0
}

impl History {
    pub fn get(&self, path: &str) -> Record {
        self.songs.get(path).copied().unwrap_or_default()
    }

    fn change(&mut self, path: &str, f: impl FnOnce(&mut Record)) {
        let mut record = self.get(path);
        f(&mut record);
        if record == Record::default() {
            self.songs.remove(path);
        } else if self.songs.len() < MAX_SONGS || self.songs.contains_key(path) {
            self.songs.insert(path.to_string(), record);
        }
    }

    pub fn set_favourite(&mut self, path: &str, on: bool) {
        self.change(path, |r| r.favourite = on);
    }

    pub fn played(&mut self, path: &str, now: i64) {
        self.change(path, |r| {
            r.plays = r.plays.saturating_add(1);
            r.last = now;
        });
    }

    fn known<'a>(&'a self, lib: &'a Library) -> impl Iterator<Item = (SongId, &'a Record)> + 'a {
        self.songs.iter().filter_map(|(path, r)| Some((lib.find(path)?, r)))
    }

    /// In the order of the library; see [`crate::views::sort`].
    pub fn favourites(&self, lib: &Library) -> Vec<SongId> {
        let mut list: Vec<SongId> = self.known(lib).filter(|(_, r)| r.favourite).map(|(id, _)| id).collect();
        list.sort_unstable();
        list
    }

    fn top<K: Ord>(&self, lib: &Library, key: impl Fn(&Record) -> K) -> Vec<SongId> {
        let mut list: Vec<_> = self
            .known(lib)
            .filter(|(_, r)| r.plays > 0)
            .map(|(id, r)| (Reverse(key(r)), id))
            .collect();
        list.sort_unstable();
        list.into_iter().map(|(_, id)| id).take(LIST_LENGTH).collect()
    }

    pub fn recent(&self, lib: &Library) -> Vec<SongId> {
        self.top(lib, |r| r.last)
    }

    pub fn most_played(&self, lib: &Library) -> Vec<SongId> {
        self.top(lib, |r| (r.plays, r.last))
    }

    pub fn save(&self) -> String {
        let mut paths: Vec<&String> = self.songs.keys().collect();
        paths.sort_unstable();
        let mut w = Writer::new(KIND);
        for path in paths {
            let r = &self.songs[path];
            w.text(path)
                .number(u8::from(r.favourite))
                .number(r.plays)
                .number(r.last)
                .end_record();
        }
        w.finish()
    }

    /// The second result is false when the file is damaged: keep a copy before it is written again.
    pub fn load(data: &[u8]) -> (History, bool) {
        let mut history = History::default();
        let whole = read(data, KIND, |mut f| {
            let path = f.text();
            let record = Record {
                favourite: f.number::<u8>() != 0,
                plays: f.number(),
                last: f.number(),
            };
            history.change(&path, |r| *r = record);
        });
        (history, whole)
    }
}
