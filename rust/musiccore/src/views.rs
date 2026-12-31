//! Albums, artists, sorted songs and search. A view is a list of [`SongId`]; it is made again when the library
//! changes.
use alloc::string::String;
use alloc::vec::Vec;
use core::cmp::Ordering;
use core::ops::Range;

use hashbrown::HashMap;

use textfold::{fold, fold_into};
use crate::library::{Library, Song, SongId, Text};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SortBy {
    Title,
    Artist,
    Album,
    Duration,
    Year,
}

/// The rank of every text in `texts` when they are sorted without case and accents. Comparing ranks is much
/// quicker than comparing folded texts again and again. The empty text comes last.
fn ranks(lib: &Library, texts: impl Iterator<Item = Text>) -> HashMap<Text, u32> {
    let mut rank: HashMap<Text, u32> = texts.map(|t| (t, 0)).collect();
    let mut sorted: Vec<(bool, String, Text)> = rank.keys().map(|&t| (t.is_empty(), fold(lib.text(t)), t)).collect();
    // texts that differ only in case and accents still need a fixed order
    sorted.sort_unstable_by(|a, b| (a.0, &a.1, lib.text(a.2)).cmp(&(b.0, &b.1, lib.text(b.2))));
    for (i, (_, _, t)) in sorted.iter().enumerate() {
        rank.insert(*t, i as u32);
    }
    rank
}

/// Whose album it is: an album of several artists stays one album.
fn album_artist(s: &Song) -> Text {
    match (s.album_artist.is_empty(), s.compilation) {
        (false, _) => s.album_artist,
        (true, true) => Text::EMPTY,
        (true, false) => s.artist,
    }
}

fn track_order(a: &Song, b: &Song) -> Ordering {
    // no number comes last
    let key = |s: &Song| (s.disc.max(1), s.track.wrapping_sub(1));
    key(a).cmp(&key(b))
}

/// Puts `songs` in order. Songs that are equal in `by` keep a sensible order: artist, album, track, title.
pub fn sort(lib: &Library, songs: &mut [SongId], by: SortBy, descending: bool) {
    let all = songs.iter().flat_map(|&id| {
        let s = lib.song(id);
        [s.title, s.artist, s.album]
    });
    let rank = ranks(lib, all);
    songs.sort_unstable_by(|&a, &b| {
        let (x, y) = (lib.song(a), lib.song(b));
        let text = |f: fn(&Song) -> Text| rank[&f(x)].cmp(&rank[&f(y)]);
        let first = match by {
            SortBy::Title => text(|s| s.title),
            SortBy::Artist => text(|s| s.artist),
            SortBy::Album => text(|s| s.album),
            SortBy::Duration => x.duration_ms.cmp(&y.duration_ms),
            SortBy::Year => x.year.cmp(&y.year),
        };
        (if descending { first.reverse() } else { first })
            .then_with(|| text(|s| s.artist))
            .then_with(|| text(|s| s.album))
            .then_with(|| track_order(x, y))
            .then_with(|| text(|s| s.title))
            .then(a.cmp(&b))
    });
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Album {
    /// Empty for the songs without an album.
    pub title: Text,
    /// Empty for an album of several artists that names none.
    pub artist: Text,
    /// The latest year in its songs, 0 when none has one.
    pub year: u16,
    /// The first cover in its songs.
    pub cover: u64,
    pub duration_ms: u64,
    /// Its songs, in album order: a part of [`Albums::songs`].
    pub songs: Range<usize>,
}

#[derive(Clone, Debug, Default)]
pub struct Albums {
    pub list: Vec<Album>,
    pub songs: Vec<SongId>,
}

impl Albums {
    pub fn songs_of(&self, album: usize) -> &[SongId] {
        &self.songs[self.list[album].songs.clone()]
    }

    /// Albums by title. Songs without an album are one album at the end.
    pub fn new(lib: &Library) -> Albums {
        let owner = |s: &Song| {
            if s.album.is_empty() {
                Text::EMPTY
            } else {
                album_artist(s)
            }
        };
        let mut songs: Vec<SongId> = lib.ids().collect();
        let rank = ranks(
            lib,
            songs
                .iter()
                .flat_map(|&id| [lib.song(id).title, lib.song(id).album, owner(lib.song(id))]),
        );
        songs.sort_unstable_by(|&a, &b| {
            let (x, y) = (lib.song(a), lib.song(b));
            let key = |s: &Song| (rank[&s.album], rank[&owner(s)]);
            (key(x).cmp(&key(y)))
                .then_with(|| track_order(x, y))
                .then_with(|| rank[&x.title].cmp(&rank[&y.title]))
                .then(a.cmp(&b))
        });
        let mut list: Vec<Album> = Vec::new();
        for (i, &id) in songs.iter().enumerate() {
            let s = lib.song(id);
            let same = list.last().is_some_and(|a| a.title == s.album && a.artist == owner(s));
            if !same {
                let songs = i..i;
                list.push(Album {
                    title: s.album,
                    artist: owner(s),
                    year: 0,
                    cover: 0,
                    duration_ms: 0,
                    songs,
                });
            }
            if let Some(a) = list.last_mut() {
                a.songs.end = i + 1;
                a.year = a.year.max(s.year);
                a.duration_ms += u64::from(s.duration_ms);
                if a.cover == 0 {
                    a.cover = s.cover;
                }
            }
        }
        Albums { list, songs }
    }

    /// Newest first; albums without a year at the end.
    pub fn sort_by_year(&mut self) {
        // stable: albums of one year stay in the order of their titles
        self.list.sort_by_key(|a| core::cmp::Reverse(a.year));
    }

    /// Artists by name with their albums, oldest first, as numbers into [`Albums::list`]. An album is with the
    /// artist it belongs to; guests on single songs do not get an entry.
    pub fn artists(&self, lib: &Library) -> Vec<Artist> {
        let rank = ranks(lib, self.list.iter().map(|a| a.artist));
        let mut order: Vec<usize> = (0..self.list.len()).collect();
        order.sort_by_key(|&i| {
            (
                rank[&self.list[i].artist],
                self.list[i].title.is_empty(),
                self.list[i].year,
            )
        });
        let mut artists: Vec<Artist> = Vec::new();
        for i in order {
            let name = self.list[i].artist;
            match artists.last_mut() {
                Some(a) if a.name == name => a.albums.push(i),
                _ => artists.push(Artist {
                    name,
                    albums: alloc::vec![i],
                }),
            }
        }
        artists
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Artist {
    /// Empty for songs without an artist and albums of several artists.
    pub name: Text,
    pub albums: Vec<usize>,
}

/// What is typed into the search field.
pub struct Search {
    words: Vec<String>,
}

impl Search {
    pub fn new(text: &str) -> Search {
        Search {
            words: fold(text).split_whitespace().map(String::from).collect(),
        }
    }

    /// Nothing to look for: show everything.
    pub fn is_empty(&self) -> bool {
        self.words.is_empty()
    }

    /// Keeps the songs that have every word in title, artist, album or album artist.
    pub fn filter(&self, lib: &Library, songs: &mut Vec<SongId>) {
        let mut line = String::new();
        songs.retain(|&id| {
            let s = lib.song(id);
            line.clear();
            for t in [s.title, s.artist, s.album, s.album_artist] {
                fold_into(lib.text(t), &mut line);
                line.push('\n');
            }
            self.words.iter().all(|w| line.contains(w.as_str()))
        });
    }

    pub fn matches(&self, text: &str) -> bool {
        let text = fold(text);
        self.words.iter().all(|w| text.contains(w.as_str()))
    }
}
