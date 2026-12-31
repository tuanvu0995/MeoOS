//! Brings a library up to date with the folders on disk. Only new and changed files are read.
//!
//! The scan works in small steps, so that its program can report progress and save in between. Reading a damaged
//! file can end that program: [`Disk::reading`] lets it leave a note first, and the next scan gets that note as
//! `crashed` and skips the file until it changes.
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::library::{Details, Library, SongId, Stamp};
use crate::path::{is_in, MAX_PATH};

/// Folders deeper than this below a root are left out.
const MAX_DEPTH: usize = 24;
const SONGS: [&str; 8] = ["mp3", "m4a", "aac", "flac", "ogg", "oga", "opus", "wav"];

pub enum Entry {
    Folder,
    File(Stamp),
    /// A picture that can be the cover of the songs beside it; the lowest number is taken.
    Picture(usize),
}

/// What the scan needs from the system.
pub trait Disk {
    /// Calls `each` for everything in `folder`. False when the folder cannot be read.
    fn list(&mut self, folder: &str, each: &mut dyn FnMut(&str, Entry)) -> bool;
    /// `path` is about to be read. The note is stale once the scan is done.
    fn reading(&mut self, path: &str);
    /// Reads the tags and length of a song. `picture` is the path of a picture in its folder. `None` when the
    /// file is not sound that can be played.
    fn details(&mut self, path: &str, picture: Option<&str>) -> Option<Details>;
}

/// Has `file` the name of a song?
pub fn is_song(file: &str) -> bool {
    let song = |(_, t): (&str, &str)| SONGS.iter().any(|x| x.eq_ignore_ascii_case(t));
    !file.starts_with('.') && file.rsplit_once('.').is_some_and(song)
}

pub struct Scan {
    library: Library,
    /// Per song of `library`: it is still there.
    seen: Vec<bool>,
    folders: Vec<(String, usize)>,
    /// Songs of the folder at hand, last one first.
    files: Vec<(String, Stamp)>,
    picture: Option<String>,
    crashed: Option<String>,
    read_all: bool,
    /// Songs found so far, and how many of them had to be read.
    pub found: usize,
    pub read: usize,
}

impl Scan {
    /// `library` is the last known state of the folders `roots`. `read_all` reads the unchanged files too.
    pub fn new(library: Library, roots: &[&str], crashed: Option<&str>, read_all: bool) -> Scan {
        let inside_another = |i: usize| {
            roots
                .iter()
                .enumerate()
                .any(|(j, r)| i != j && is_in(r, roots[i]) && (j < i || !is_in(roots[i], r)))
        };
        let folders = (0..roots.len())
            .rev()
            .filter(|&i| !inside_another(i))
            .map(|i| (roots[i].trim_end_matches('/').to_string(), 0))
            .collect();
        Scan {
            seen: alloc::vec![false; library.len()],
            library,
            folders,
            files: Vec::new(),
            picture: None,
            crashed: crashed.map(String::from),
            read_all,
            found: 0,
            read: 0,
        }
    }

    /// Does the next piece of work: one folder or one song. False when all is done.
    pub fn step(&mut self, disk: &mut impl Disk) -> bool {
        if let Some((path, stamp)) = self.files.pop() {
            self.song(disk, &path, stamp);
        } else if let Some((folder, depth)) = self.folders.pop() {
            self.folder(disk, folder, depth);
        } else {
            return false;
        }
        true
    }

    fn folder(&mut self, disk: &mut impl Disk, folder: String, depth: usize) {
        let mut inner = Vec::new();
        let mut files = Vec::new();
        let mut picture: Option<(usize, String)> = None;
        let listed = disk.list(&folder, &mut |name, entry| {
            if name.starts_with('.') || folder.len() + 1 + name.len() > MAX_PATH {
                return;
            }
            let path = || {
                let mut p = folder.clone();
                p.push('/');
                p.push_str(name);
                p
            };
            match entry {
                Entry::Folder if depth < MAX_DEPTH => inner.push((path(), depth + 1)),
                Entry::File(stamp) if is_song(name) => files.push((path(), stamp)),
                Entry::Picture(rank) if picture.as_ref().is_none_or(|(r, _)| rank < *r) => {
                    picture = Some((rank, path()));
                }
                _ => {}
            }
        });
        if !listed {
            // a drive that is away or fails is no reason to forget the songs on it
            for id in self.library.ids() {
                if is_in(&folder, &self.library.path(id)) {
                    self.see(id);
                }
            }
            return;
        }
        // both lists are worked off from their end
        inner.sort_unstable_by(|a, b| b.0.cmp(&a.0));
        files.sort_unstable_by(|a, b| b.0.cmp(&a.0));
        self.folders.append(&mut inner);
        self.files = files;
        self.picture = picture.map(|(_, path)| path);
    }

    fn see(&mut self, id: SongId) {
        let i = id.0 as usize;
        if i >= self.seen.len() {
            self.seen.resize(i + 1, false);
        }
        if !self.seen[i] {
            self.seen[i] = true;
            self.found += 1;
        }
    }

    fn song(&mut self, disk: &mut impl Disk, path: &str, stamp: Stamp) {
        let known = self.library.find(path);
        if let Some(id) = known {
            if !self.read_all && self.library.song(id).stamp == stamp && self.crashed.as_deref() != Some(path) {
                self.see(id);
                return;
            }
        }
        let details = if self.crashed.as_deref() == Some(path) {
            None
        } else {
            self.read += 1;
            disk.reading(path);
            disk.details(path, self.picture.as_deref())
        };
        let details = details.unwrap_or(Details {
            broken: true,
            ..Details::default()
        });
        if let Some(id) = self.library.add(path, stamp, &details) {
            self.see(id);
        }
    }

    /// The library as known now: new songs are in, lost ones are not out yet. For saving during a long scan.
    pub fn library(&self) -> &Library {
        &self.library
    }

    /// [`Library::set_loose`] of the library being scanned.
    pub fn set_loose(&mut self, path: &str, stamp: Stamp, details: &Details) -> Option<SongId> {
        self.library.set_loose(path, stamp, details)
    }

    /// The new library, once [`Scan::step`] has returned false.
    pub fn finish(self) -> Library {
        let mut out = Library::new();
        out.keep_loose(&self.library);
        for id in self
            .library
            .ids()
            .filter(|id| self.seen.get(id.0 as usize) == Some(&true))
        {
            out.add_from(&self.library, id);
        }
        out
    }
}
