//! The music on disk and what the app keeps about it: the library and its scan, playlists, favourites and play
//! counts, and the extra folders. Formats: docs/apps/music.md, "Files".

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use musiccore::history::History;
use musiccore::library::{Details, Library, SongId, Stamp};
use musiccore::playlist::{self, Entry as PlaylistEntry};
use musiccore::scan::{Disk, Entry, Scan};
use meokit::{fs, sys};

use super::source::{open_song, FileSource};

/// The most of a playlist, a state file or the index that is read into memory.
const MAX_STATE_BYTES: usize = 4 << 20;
/// The time one `scan_step` takes at most, so that the window keeps answering.
const SCAN_MS: u32 = 30;
/// The optional codecs of this build, kept beside the index: after a build with other ones every file is read again,
/// since what can be played has changed.
const CODECS: &str = "";

pub struct Playlist {
    pub name: String,
    pub entries: Vec<PlaylistEntry>,
}

pub struct Catalog {
    pub library: Library,
    pub history: History,
    /// Sorted by name.
    pub playlists: Vec<Playlist>,
    /// `<home>/Music`.
    pub music: String,
    /// `<home>/.appdata/music`.
    pub data: String,
    folders: Vec<String>,
    scan: Option<Scan>,
    /// The index was made by a build with other codecs: the next scan reads every file.
    reread: bool,
    /// False when the history file is there and could not be read: it is then not written over.
    keep_history: bool,
    /// Counts the changes of the library: views made from it are made again when it moves.
    pub version: u32,
}

/// Writes a new file beside `path` and renames it over, so that a power cut leaves the old or the new state.
pub fn save(path: &str, data: &str) -> bool {
    let temporary = format!("{path}.new");
    let written = fs::File::open_no_follow(&temporary, fs::Mode::Write).and_then(|mut f| f.write_all(data.as_bytes()));
    written.is_ok() && fs::rename(&temporary, path).is_ok()
}

pub fn load(path: &str) -> Option<Vec<u8>> {
    fs::read_max(path, MAX_STATE_BYTES).ok()
}

/// What a song file says about itself; `None` when it is not sound that can be played. The one place where the
/// app reads tags: it moves to the song helper process (docs/apps/audio-decoding.md).
fn read_tags(path: &str, picture: Option<&str>) -> Option<Details> {
    let (info, tags) = songfile::describe(FileSource::open(path)?).ok()?;
    // a tag can hold line breaks and other control characters, which no list shows
    let text = |t: Option<String>| t.unwrap_or_default().replace(char::is_control, " ");
    let cover = tags.cover.as_ref().map(|c| songfile::cover_id(&c.data)).or_else(|| picture.map(|p| songfile::cover_id(p.as_bytes())));
    Some(Details {
        title: text(tags.title),
        artist: text(tags.artist),
        album: text(tags.album),
        album_artist: text(tags.album_artist),
        genre: text(tags.genre),
        year: tags.year.unwrap_or(0),
        track: tags.track.unwrap_or(0),
        disc: tags.disc.unwrap_or(0),
        compilation: tags.compilation,
        duration_ms: u32::try_from(info.duration_ms().unwrap_or(0)).unwrap_or(u32::MAX),
        cover: cover.unwrap_or(0),
        // a codec this build has no decoder for: the song is listed with its tags, and cannot be played
        broken: !info.codec.supported(),
    })
}

struct RealDisk<'a> {
    note: &'a str,
    /// The folders the library is made from.
    roots: &'a [String],
}

impl Disk for RealDisk<'_> {
    fn list(&mut self, folder: &str, each: &mut dyn FnMut(&str, Entry)) -> bool {
        let Ok(entries) = fs::read_dir(folder) else { return false };
        // A root with nothing in it but our playlists folder may be the place of a drive that is not there yet: it
        // counts as unreadable, so that the songs under it are kept.
        let bare = entries.iter().all(|e| e.name.starts_with('.') || (e.is_dir && e.name == "Playlists"));
        if bare && self.roots.iter().any(|r| r == folder) {
            return false;
        }
        for e in &entries {
            let entry = if e.is_dir {
                Entry::Folder
            } else if let Some(rank) = songfile::cover_rank(&e.name) {
                Entry::Picture(rank)
            } else {
                Entry::File(Stamp { size: u64::from(e.size), modified: 0 })
            };
            each(&e.name, entry);
        }
        true
    }

    fn reading(&mut self, path: &str) {
        let _ = fs::File::open_no_follow(self.note, fs::Mode::Write).and_then(|mut f| f.write_all(path.as_bytes()));
    }

    fn details(&mut self, path: &str, picture: Option<&str>) -> Option<Details> {
        read_tags(path, picture)
    }
}

fn home() -> String {
    meokit::sandbox::home_dir().trim_end_matches('/').to_string()
}

/// `<home>/.appdata/music`, made if it is not there.
pub fn data_folder() -> String {
    let home = home();
    let data = format!("{home}/.appdata/music");
    for dir in [format!("{home}/.appdata"), data.clone(), format!("{data}/cache")] {
        let _ = fs::create_dir(&dir);
    }
    data
}

impl Catalog {
    pub fn open() -> Catalog {
        let music = format!("{}/Music", home());
        let data = data_folder();
        // Only at the first start: later, a missing folder may be a drive that is away, and writing into its place
        // would hide what is on it.
        if !fs::exists(&format!("{data}/cache/index")) {
            for dir in [music.clone(), format!("{music}/Playlists")] {
                let _ = fs::create_dir(&dir);
            }
        }
        let folders = load(&format!("{data}/folders"))
            .map(|d| String::from_utf8_lossy(&d).lines().filter(|l| l.starts_with('/')).map(String::from).collect())
            .unwrap_or_default();
        let library = load(&format!("{data}/cache/index")).map(|d| Library::load(&d).0).unwrap_or_default();
        let history_file = format!("{data}/history");
        let stored = load(&history_file);
        let keep_history = stored.is_some() || !fs::exists(&history_file);
        let history = stored
            .map(|d| {
                let (history, whole) = History::load(&d);
                if !whole {
                    let _ = fs::copy_file(&history_file, &format!("{history_file}.damaged"));
                }
                history
            })
            .unwrap_or_default();
        let reread = load(&format!("{data}/cache/codecs")).is_none_or(|c| c != CODECS.as_bytes());
        let mut catalog =
            Catalog { library, history, playlists: Vec::new(), music, data, folders, scan: None, reread, keep_history, version: 1 };
        catalog.load_playlists();
        catalog.start_scan();
        catalog
    }

    fn note_path(&self) -> String {
        format!("{}/cache/reading", self.data)
    }

    pub fn start_scan(&mut self) {
        let mut roots: Vec<&str> = alloc::vec![self.music.as_str()];
        roots.extend(self.folders.iter().map(String::as_str));
        // a note that is still there names the file that ended the last scan
        let crashed = load(&self.note_path()).map(|d| String::from_utf8_lossy(&d).into_owned());
        let old = core::mem::take(&mut self.library);
        let scan = Scan::new(old, &roots, crashed.as_deref(), self.reread);
        self.scan = Some(scan);
    }

    pub fn scanning(&self) -> bool {
        self.scan.is_some()
    }

    /// The library to show: the scan's while one runs.
    pub fn songs(&self) -> &Library {
        self.scan.as_ref().map_or(&self.library, |s| s.library())
    }

    /// The song that plays for the file at this absolute path: the library's own, else the file as it is, held
    /// beside the library ([`Library::set_loose`]). `None` when it cannot be played: missing, damaged, or of a
    /// codec this build leaves out.
    pub fn song_at(&mut self, path: &str) -> Option<SongId> {
        let known = self.songs().find(path);
        // a song the library calls broken is not opened: reading it may be what ended a scan
        if known.is_some_and(|id| self.songs().song(id).broken) {
            return None;
        }
        open_song(path).ok()?;
        if known.is_some() {
            return known;
        }
        let stamp = Stamp { size: fs::stat(path).ok()?.0, modified: 0 };
        let details = read_tags(path, None).filter(|d| !d.broken)?;
        match &mut self.scan {
            Some(scan) => scan.set_loose(path, stamp, &details),
            None => self.library.set_loose(path, stamp, &details),
        }
    }

    /// Does a few pieces of the scan. When it ends, the songs are numbered anew: it then returns the path of
    /// every old number, so that whoever holds numbers can find its songs again.
    pub fn scan_step(&mut self) -> Option<Vec<String>> {
        let note = self.note_path();
        let mut roots = alloc::vec![self.music.clone()];
        roots.extend(self.folders.iter().cloned());
        let scan = self.scan.as_mut()?;
        let mut disk = RealDisk { note: &note, roots: &roots };
        let begun = sys::now_ms();
        let read_before = scan.read;
        let mut more = true;
        while more && sys::now_ms().wrapping_sub(begun) < SCAN_MS {
            more = scan.step(&mut disk);
        }
        if scan.read != read_before {
            self.version += 1;
        }
        let mut paths = None;
        if !more {
            if let Some(scan) = self.scan.take() {
                paths = Some(scan.library().ids().map(|id| scan.library().path(id)).collect());
                let changed = scan.read > 0;
                let count = scan.library().len();
                self.library = scan.finish();
                if changed || self.library.len() != count {
                    let _ = save(&format!("{}/cache/index", self.data), &self.library.save());
                }
                if core::mem::take(&mut self.reread) {
                    let _ = save(&format!("{}/cache/codecs", self.data), CODECS);
                }
                self.version += 1;
            }
            let _ = fs::remove(&note);
        }
        paths
    }

    pub fn add_folder(&mut self, folder: &str) -> bool {
        let folder = folder.trim().trim_end_matches('/');
        if !folder.starts_with('/') || fs::read_dir(folder).is_err() || self.scan.is_some() {
            return false;
        }
        if !self.folders.iter().any(|f| f == folder) {
            self.folders.push(folder.to_string());
            let _ = save(&format!("{}/folders", self.data), &self.folders.join("\n"));
        }
        self.start_scan();
        true
    }

    pub fn save_history(&self) {
        if !self.keep_history {
            return;
        }
        let _ = save(&format!("{}/history", self.data), &self.history.save());
    }

    fn playlist_folder(&self) -> String {
        format!("{}/Playlists", self.music)
    }

    fn playlist_path(&self, name: &str) -> String {
        format!("{}/{name}.m3u8", self.playlist_folder())
    }

    /// Reads the playlists again: at the start, and before one is shown or changed.
    pub fn load_playlists(&mut self) {
        let before: Vec<(String, Vec<PlaylistEntry>)> =
            self.playlists.drain(..).map(|p| (p.name, p.entries)).collect();
        let folder = self.playlist_folder();
        let Ok(entries) = fs::read_dir(&folder) else { return };
        for e in entries.iter().filter(|e| !e.is_dir) {
            if let Some(name) = e.name.strip_suffix(".m3u8") {
                if let Some(data) = load(&format!("{folder}/{}", e.name)) {
                    self.playlists.push(Playlist { name: name.to_string(), entries: playlist::read(&data, &folder) });
                }
            }
        }
        self.sort_playlists();
        if before.len() != self.playlists.len()
            || before.iter().zip(&self.playlists).any(|(old, new)| old.0 != new.name || old.1 != new.entries)
        {
            self.version += 1;
        }
    }

    pub fn playlist(&self, name: &str) -> Option<usize> {
        self.playlists.iter().position(|p| p.name == name)
    }

    fn sort_playlists(&mut self) {
        self.playlists.sort_by_key(|p| fs::lower(&p.name));
    }

    fn save_playlist(&self, index: usize) -> bool {
        let p = &self.playlists[index];
        save(&self.playlist_path(&p.name), &playlist::write(&p.entries, &self.playlist_folder()))
    }

    fn taken(&self, name: &str) -> bool {
        self.playlists.iter().any(|p| p.name.eq_ignore_ascii_case(name)) || fs::exists(&self.playlist_path(name))
    }

    /// Makes an empty playlist; returns its name.
    pub fn new_playlist(&mut self, typed: &str) -> Option<String> {
        let name = playlist::free_name(&playlist::clean_name(typed)?, |n| self.taken(n));
        for dir in [self.music.clone(), self.playlist_folder()] {
            let _ = fs::create_dir(&dir);
        }
        self.playlists.push(Playlist { name: name.clone(), entries: Vec::new() });
        if !self.save_playlist(self.playlists.len() - 1) {
            self.playlists.pop();
            return None;
        }
        self.sort_playlists();
        Some(name)
    }

    /// Returns the new name.
    pub fn rename_playlist(&mut self, index: usize, typed: &str) -> Option<String> {
        let old = self.playlists.get(index)?.name.clone();
        let wanted = playlist::clean_name(typed)?;
        if wanted == old {
            return Some(old);
        }
        let name = playlist::free_name(&wanted, |n| !n.eq_ignore_ascii_case(&old) && self.taken(n));
        fs::rename(&self.playlist_path(&old), &self.playlist_path(&name)).ok()?;
        self.playlists[index].name = name.clone();
        self.sort_playlists();
        Some(name)
    }

    /// The list goes to the trash, the songs stay.
    pub fn delete_playlist(&mut self, name: &str) {
        let _ = fs::trash(&self.playlist_path(name));
        self.load_playlists();
        self.version += 1;
    }

    /// Adds to the list as it is on disk now.
    pub fn add_to_playlist(&mut self, name: &str, ids: &[SongId]) {
        self.load_playlists();
        let Some(index) = self.playlist(name) else { return };
        let library = self.scan.as_ref().map_or(&self.library, |s| s.library());
        let p = &mut self.playlists[index];
        for &id in ids {
            let song = library.song(id);
            let label = format!("{} - {}", library.text(song.artist), library.text(song.title));
            if let Some(e) = PlaylistEntry::new(&library.path(id), &label, Some(song.duration_ms / 1000)) {
                if p.entries.len() < playlist::MAX_ENTRIES {
                    p.entries.push(e);
                }
            }
        }
        self.save_playlist(index);
        self.version += 1;
    }

    /// Takes out the entry that was shown at `entry` with `path`; if the file has changed, the first entry with
    /// that path, and nothing when it is gone.
    pub fn remove_from_playlist(&mut self, name: &str, entry: usize, path: &str) {
        self.load_playlists();
        let Some(index) = self.playlist(name) else { return };
        let entries = &mut self.playlists[index].entries;
        let same = |e: &PlaylistEntry| e.path == path;
        let at = if entries.get(entry).is_some_and(same) { Some(entry) } else { entries.iter().position(same) };
        if let Some(at) = at {
            entries.remove(at);
            self.save_playlist(index);
            self.version += 1;
        }
    }
}
