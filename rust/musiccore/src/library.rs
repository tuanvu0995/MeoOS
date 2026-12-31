//! The songs. A library of 100,000 songs has to fit in little memory, so texts live once in one big buffer and a
//! song holds only where they start.
use alloc::string::String;
use alloc::vec::Vec;
use core::hash::BuildHasher;

use hashbrown::{DefaultHashBuilder, HashMap, HashTable};

use crate::path::{cut, split, MAX_PATH};
use crate::records::{read, Writer};

/// More songs than this are not taken in.
pub const MAX_SONGS: usize = 200_000;
/// Longest title or name that is kept, in bytes.
pub const MAX_TEXT: usize = 255;
const KIND: &str = "senos-music-index 1";

/// Place of a text in the library. Equal texts of one library have the same place.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub struct Text(u32);

impl Text {
    pub const EMPTY: Text = Text(0);

    pub fn is_empty(self) -> bool {
        self == Text::EMPTY
    }
}

/// Every text once, each behind its length in two bytes.
struct Texts {
    bytes: Vec<u8>,
    known: HashTable<u32>,
    hasher: DefaultHashBuilder,
}

fn text_at(bytes: &[u8], at: u32) -> &str {
    let at = at as usize;
    let len = u16::from_le_bytes([bytes[at], bytes[at + 1]]) as usize;
    // only whole texts are ever added
    core::str::from_utf8(&bytes[at + 2..at + 2 + len]).unwrap_or("")
}

impl Texts {
    fn new() -> Texts {
        // the empty text is at 0
        Texts {
            bytes: alloc::vec![0, 0],
            known: HashTable::new(),
            hasher: DefaultHashBuilder::default(),
        }
    }

    fn find(&self, text: &str) -> Option<Text> {
        if text.is_empty() {
            return Some(Text::EMPTY);
        }
        self.known
            .find(self.hasher.hash_one(text), |&t| text_at(&self.bytes, t) == text)
            .map(|&t| Text(t))
    }

    /// `text` has at most `MAX_PATH` bytes.
    fn add(&mut self, text: &str) -> Option<Text> {
        if let Some(t) = self.find(text) {
            return Some(t);
        }
        let at = u32::try_from(self.bytes.len()).ok()?;
        self.bytes.extend_from_slice(&(text.len() as u16).to_le_bytes());
        self.bytes.extend_from_slice(text.as_bytes());
        let Texts { bytes, known, hasher } = self;
        known.insert_unique(hasher.hash_one(text), at, |&t| hasher.hash_one(text_at(bytes, t)));
        Some(Text(at))
    }
}

/// Number of a song in one library. Loading or scanning the library again can change it: see
/// [`Library::find`] to come from the old to the new one.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct SongId(pub u32);

impl SongId {
    /// The one song that can be held beside the library, see [`Library::set_loose`].
    pub const LOOSE: SongId = SongId(u32::MAX);
}

/// What is known of a file on disk, to notice that it has changed.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Stamp {
    pub size: u64,
    /// Time of the last change, or 0 when the file system does not keep it.
    pub modified: i64,
}

/// What a file says about itself, as the scanner found it.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Details {
    pub title: String,
    pub artist: String,
    pub album: String,
    pub album_artist: String,
    pub genre: String,
    pub year: u16,
    pub track: u16,
    pub disc: u16,
    pub compilation: bool,
    pub duration_ms: u32,
    /// Names the cover picture in the cache of the app, 0 for none.
    pub cover: u64,
    /// The file could not be read. The song is listed, but cannot be played.
    pub broken: bool,
}

/// One song. Texts are read with [`Library::text`].
#[derive(Clone, Copy, Debug)]
pub struct Song {
    pub folder: Text,
    pub file: Text,
    pub title: Text,
    pub artist: Text,
    pub album: Text,
    pub album_artist: Text,
    pub genre: Text,
    pub duration_ms: u32,
    pub cover: u64,
    pub stamp: Stamp,
    pub year: u16,
    pub track: u16,
    pub disc: u16,
    pub compilation: bool,
    pub broken: bool,
}

pub struct Library {
    songs: Vec<Song>,
    texts: Texts,
    by_path: HashMap<(Text, Text), SongId>,
    /// A file that plays without being part of the library.
    loose: Option<Song>,
}

impl Default for Library {
    fn default() -> Library {
        Library::new()
    }
}

impl Library {
    pub fn new() -> Library {
        Library {
            songs: Vec::new(),
            texts: Texts::new(),
            by_path: HashMap::new(),
            loose: None,
        }
    }

    pub fn len(&self) -> usize {
        self.songs.len()
    }

    pub fn is_empty(&self) -> bool {
        self.songs.is_empty()
    }

    pub fn ids(&self) -> impl Iterator<Item = SongId> {
        (0..self.songs.len() as u32).map(SongId)
    }

    /// `id` comes from this library.
    pub fn song(&self, id: SongId) -> &Song {
        if let (SongId::LOOSE, Some(song)) = (id, &self.loose) {
            return song;
        }
        &self.songs[id.0 as usize]
    }

    pub fn text(&self, text: Text) -> &str {
        text_at(&self.texts.bytes, text.0)
    }

    pub fn path(&self, id: SongId) -> String {
        let song = self.song(id);
        let mut path = String::from(self.text(song.folder));
        path.push('/');
        path.push_str(self.text(song.file));
        path
    }

    /// The song with this absolute path.
    pub fn find(&self, path: &str) -> Option<SongId> {
        let (folder, file) = split(path);
        self.by_path
            .get(&(self.texts.find(folder)?, self.texts.find(file)?))
            .copied()
    }

    /// Adds a song or replaces the one with the same path. `None` when the library is full or the path is not
    /// usable (relative, or too long).
    pub fn add(&mut self, path: &str, stamp: Stamp, details: &Details) -> Option<SongId> {
        let song = self.entry(path, stamp, details)?;
        let key = (song.folder, song.file);
        if let Some(&id) = self.by_path.get(&key) {
            self.songs[id.0 as usize] = song;
            return Some(id);
        }
        if self.songs.len() >= MAX_SONGS {
            return None;
        }
        let id = SongId(self.songs.len() as u32);
        self.songs.push(song);
        self.by_path.insert(key, id);
        Some(id)
    }

    /// Holds one song beside the library, in place of the one held before, as [`SongId::LOOSE`]: it can be read
    /// and played by that number, but is not one of the library's songs. [`Library::ids`], [`Library::len`],
    /// [`Library::find`] and the index file leave it out. `None` when the path is not usable.
    pub fn set_loose(&mut self, path: &str, stamp: Stamp, details: &Details) -> Option<SongId> {
        self.loose = Some(self.entry(path, stamp, details)?);
        Some(SongId::LOOSE)
    }

    /// Takes over the song `old` holds beside itself.
    pub(crate) fn keep_loose(&mut self, old: &Library) {
        if old.loose.is_some() {
            let id = SongId::LOOSE;
            self.set_loose(&old.path(id), old.song(id).stamp, &old.details(id));
        }
    }

    /// What the library keeps of a file, its texts stored.
    fn entry(&mut self, path: &str, stamp: Stamp, details: &Details) -> Option<Song> {
        let (folder, file) = split(path);
        if !path.starts_with('/') || path.len() > MAX_PATH || file.is_empty() {
            return None;
        }
        let mut text = |t: &str| self.texts.add(cut(t.trim(), MAX_TEXT));
        let mut song = Song {
            folder: Text::EMPTY,
            file: Text::EMPTY,
            // without a title the file name has to do
            title: text(if details.title.trim().is_empty() {
                stem(file)
            } else {
                &details.title
            })?,
            artist: text(&details.artist)?,
            album: text(&details.album)?,
            album_artist: text(&details.album_artist)?,
            genre: text(&details.genre)?,
            duration_ms: details.duration_ms,
            cover: details.cover,
            stamp,
            year: details.year,
            track: details.track,
            disc: details.disc,
            compilation: details.compilation,
            broken: details.broken,
        };
        (song.folder, song.file) = (self.texts.add(folder)?, self.texts.add(file)?);
        Some(song)
    }

    /// Copies a song from another library, without a new look at its file.
    pub fn add_from(&mut self, other: &Library, id: SongId) -> Option<SongId> {
        self.add(&other.path(id), other.song(id).stamp, &other.details(id))
    }

    pub fn details(&self, id: SongId) -> Details {
        let s = self.song(id);
        let text = |t| String::from(self.text(t));
        Details {
            title: text(s.title),
            artist: text(s.artist),
            album: text(s.album),
            album_artist: text(s.album_artist),
            genre: text(s.genre),
            year: s.year,
            track: s.track,
            disc: s.disc,
            compilation: s.compilation,
            duration_ms: s.duration_ms,
            cover: s.cover,
            broken: s.broken,
        }
    }

    /// The index file.
    pub fn save(&self) -> String {
        let mut w = Writer::new(KIND);
        // songs of one folder follow each other, so its name is written once
        let mut folder = Text::EMPTY;
        for s in &self.songs {
            // `/` is the root folder, whose text is empty
            w.text(match self.text(s.folder) {
                _ if s.folder == folder => "",
                "" => "/",
                name => name,
            });
            folder = s.folder;
            for t in [s.file, s.title, s.artist, s.album, s.album_artist, s.genre] {
                w.text(self.text(t));
            }
            w.number(s.duration_ms)
                .number(s.cover)
                .number(s.stamp.size)
                .number(s.stamp.modified);
            w.number(s.year).number(s.track).number(s.disc);
            w.number(u8::from(s.compilation) | u8::from(s.broken) << 1).end_record();
        }
        w.finish()
    }

    /// Reads an index file. A damaged one gives the songs that were readable and `false`: scan again then.
    pub fn load(data: &[u8]) -> (Library, bool) {
        let mut lib = Library::new();
        let mut folder = String::new();
        let whole = read(data, KIND, |mut f| {
            let new = f.text();
            if !new.is_empty() {
                folder.clear();
                folder.push_str(new.trim_end_matches('/'));
            }
            let mut path = folder.clone();
            path.push('/');
            path.push_str(&f.text());
            let mut details = Details::default();
            for slot in [
                &mut details.title,
                &mut details.artist,
                &mut details.album,
                &mut details.album_artist,
                &mut details.genre,
            ] {
                *slot = f.text().into_owned();
            }
            details.duration_ms = f.number();
            details.cover = f.number();
            let stamp = Stamp {
                size: f.number(),
                modified: f.number(),
            };
            details.year = f.number();
            details.track = f.number();
            details.disc = f.number();
            let flags: u8 = f.number();
            details.compilation = flags & 1 != 0;
            details.broken = flags & 2 != 0;
            lib.add(&path, stamp, &details);
        });
        (lib, whole)
    }
}

/// A file name without its extension.
pub fn stem(file: &str) -> &str {
    match file.rsplit_once('.') {
        Some((stem, _)) if !stem.is_empty() => stem,
        _ => file,
    }
}
