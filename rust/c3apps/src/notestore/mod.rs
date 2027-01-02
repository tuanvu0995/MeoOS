//! The note store shared by the Notes and Sticky Notes apps: Markdown files in `<home>/Notes/`, folders one
//! level deep, a trash, safe saving, listing and search. No drawing; the file system is reached through the
//! `Storage` trait, so everything here is tested on the host (`tools/test-notes.sh`). The on-disk layout and
//! the rules are described in docs/apps/notes.md; change both together.
//!
//! Two apps may use the same store at the same time without talking to each other. Nothing is cached here:
//! every call reads the disk, and `Fingerprint` tells an app whether a file changed since it was loaded.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

mod storage;
#[cfg(test)]
mod tests;
mod text;

#[cfg(not(test))]
pub use storage::KernelFs;
pub use storage::{DirEntry, Error, Result, Storage};
pub use text::{file_stem, title_and_preview, title_of};
use text::{clean, cut, file_name, find_ci, is_tmp, lower, stem_matches, stem_of, valid_folder, valid_prefix, visible};

/// Longest file or directory name, in bytes (`VNAME_MAX - 1` in include/vfs.h).
pub const NAME_MAX: usize = 255;
/// Longest absolute path, in bytes (`VPATH_MAX - 1` in include/vfs.h).
pub const PATH_MAX: usize = 1023;
/// Longest file name stem (the name without ` N` and `.md`) made from a title, in bytes.
pub const STEM_MAX: usize = 40;
/// Longest title in a listing entry, in bytes.
pub const TITLE_MAX: usize = 80;
/// Longest preview in a listing entry, in bytes.
pub const PREVIEW_MAX: usize = 60;
/// Largest note that can be edited, in bytes. A larger file is listed and opened read-only.
pub const EDIT_MAX: usize = 256 * 1024;
/// Folder of the Sticky Notes app. Its files are never renamed by the store.
pub const STICKY: &str = "Sticky";
/// Directory that holds deleted notes.
pub const TRASH: &str = ".trash";

/// Bytes read from the start of a note to build its listing entry.
const HEAD_MAX: usize = 1024;
/// Extra bytes a temporary file name needs around the note name: `.` and `.tmp`.
const TMP_EXTRA: usize = 5;
/// Highest number tried by the name clash rule (`Title 2.md` .. `Title 999.md`).
const CLASH_MAX: u32 = 999;
const EXT: &str = ".md";
/// Highest number of a sticky note's file name.
pub const STICKY_MAX: u32 = 99;

/// The file name of sticky note `n`: `sticky-07.md`.
pub fn sticky_name(n: u32) -> String {
    format!("sticky-{n:02}{EXT}")
}

/// Is this a file name the Sticky Notes app uses (`sticky-NN.md`)?
pub fn is_sticky_name(name: &str) -> bool {
    name.strip_prefix("sticky-")
        .and_then(|r| r.strip_suffix(EXT))
        .is_some_and(|n| n.len() == 2 && n.bytes().all(|b| b.is_ascii_digit()))
}
const UNTITLED: &str = "Untitled";

/// Size and content hash of a file. The file system keeps no modification time, so this is how an app
/// finds out that another app changed a note: compare the value from `load` with `fingerprint` later.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Fingerprint {
    pub size: u32,
    /// FNV-1a over the first `EDIT_MAX` bytes.
    pub hash: u32,
}

impl Fingerprint {
    /// The fingerprint a file with this content has (use it after `save` instead of reading back).
    pub fn of(data: &[u8]) -> Self {
        Fingerprint { size: data.len() as u32, hash: fnv1a(&data[..data.len().min(EDIT_MAX)]) }
    }
}

fn fnv1a(data: &[u8]) -> u32 {
    data.iter().fold(0x811c_9dc5u32, |h, &b| (h ^ b as u32).wrapping_mul(0x0100_0193))
}

/// One note in a listing.
#[derive(Clone, Debug, PartialEq)]
pub struct Entry {
    /// Absolute path; this is what the other calls take.
    pub path: String,
    /// Folder name, `""` for the root. For a note in the trash: the folder it was deleted from.
    pub folder: String,
    /// File name with `.md`.
    pub name: String,
    /// Title from the text, or the file name without `.md` when the text has none.
    pub title: String,
    /// The first line of text after the title, on one line.
    pub preview: String,
    pub size: u32,
    /// Larger than `EDIT_MAX`: `load` returns only the start and `save` refuses.
    pub read_only: bool,
}

/// A search result: the note and the byte offset of the first match in its text.
#[derive(Clone, Debug, PartialEq)]
pub struct Hit {
    pub entry: Entry,
    pub offset: usize,
}

/// A note opened by `load`.
#[derive(Clone, Debug, PartialEq)]
pub struct Note {
    pub text: String,
    /// Do not save: the file is larger than `EDIT_MAX` or is not valid UTF-8, and `text` is only the part
    /// that could be read.
    pub read_only: bool,
    pub fingerprint: Fingerprint,
}

/// The order of every listing. The file system has no modification time yet, so notes are sorted by title
/// without regard to case; when it gets one, this is the only place to change.
fn sort_hits(hits: &mut [Hit]) {
    hits.sort_by_cached_key(|h| (lower(&h.entry.title), h.entry.path.clone()));
}

/// A store of notes rooted at one directory.
pub struct Store<F: Storage> {
    fs: F,
    root: String,
}

impl<F: Storage> Store<F> {
    /// Open the store at `root` (an absolute path such as `/home/<user>/Notes`, whose parent exists).
    /// Creates `root`, `Sticky` and `.trash` when missing and removes temporary files left by an
    /// interrupted save.
    pub fn open(fs: F, root: &str) -> Result<Self> {
        let root = root.trim_end_matches('/');
        if !root.starts_with('/') {
            return Err(Error::InvalidName);
        }
        let store = Store { fs, root: String::from(root) };
        for dir in ["", STICKY, TRASH] {
            let path = store.dir(dir)?;
            match store.fs.stat(&path) {
                Some((_, true)) => {}
                Some(_) => return Err(Error::Exists),
                None => store.fs.create_dir(&path)?,
            }
        }
        store.clean_tmp("");
        store.clean_tmp(TRASH);
        for folder in store.folders()? {
            store.clean_tmp(&folder);
        }
        Ok(store)
    }

    pub fn root(&self) -> &str {
        &self.root
    }

    /// The folders, `Sticky` included, sorted by name without regard to case.
    pub fn folders(&self) -> Result<Vec<String>> {
        let list = self.fs.read_dir(&self.root)?;
        let mut names: Vec<String> =
            list.into_iter().filter(|e| e.is_dir && !e.name.starts_with('.')).map(|e| e.name).collect();
        names.sort_by_cached_key(|n| lower(n));
        Ok(names)
    }

    /// The notes of one folder (`Some("")` is the root), or of the root and every folder (`None`).
    pub fn list(&self, folder: Option<&str>) -> Result<Vec<Entry>> {
        Ok(self.scan(folder, None)?.into_iter().map(|h| h.entry).collect())
    }

    /// The notes whose text contains `query`, without regard to case, in one folder or in all notes.
    /// A plain scan of the files: nothing is indexed or cached, and only the first `EDIT_MAX` bytes of a
    /// note are searched. An in-memory cache was left out to keep the store stateless between two apps.
    pub fn search(&self, folder: Option<&str>, query: &str) -> Result<Vec<Hit>> {
        let needle: Vec<char> = query.chars().flat_map(char::to_lowercase).collect();
        if needle.is_empty() {
            return Ok(Vec::new());
        }
        self.scan(folder, Some(&needle))
    }

    /// The notes in the trash. `folder` of each entry is the folder it was deleted from.
    pub fn list_trash(&self) -> Result<Vec<Entry>> {
        let mut hits = Vec::new();
        self.scan_dir(TRASH, None, &mut hits)?;
        for h in hits.iter_mut() {
            h.entry.folder = self.origin(&h.entry.name).0;
        }
        sort_hits(&mut hits);
        Ok(hits.into_iter().map(|h| h.entry).collect())
    }

    /// Read a note. At most `EDIT_MAX` bytes are loaded; see `Note::read_only`.
    pub fn load(&self, path: &str) -> Result<Note> {
        self.locate(path)?;
        let (size, bytes) = self.read_bounded(path)?;
        let text = valid_prefix(&bytes);
        Ok(Note {
            text: String::from(text),
            read_only: size as usize > EDIT_MAX || text.len() < bytes.len(),
            fingerprint: Fingerprint { size, hash: fnv1a(&bytes) },
        })
    }

    /// The current fingerprint of a note on disk (one read of at most `EDIT_MAX` bytes).
    pub fn fingerprint(&self, path: &str) -> Result<Fingerprint> {
        self.locate(path)?;
        let (size, bytes) = self.read_bounded(path)?;
        Ok(Fingerprint { size, hash: fnv1a(&bytes) })
    }

    /// Create a note in `folder` (`""` is the root) and return its path. The file name comes from the
    /// title. Not for `Sticky`: the Sticky Notes app picks its own names and calls `save`.
    pub fn create(&self, folder: &str, text: &str) -> Result<String> {
        self.check_target(folder)?;
        if text.len() > EDIT_MAX {
            return Err(Error::TooLarge);
        }
        let path = self.unique(folder, &file_stem(title_of(text)))?;
        self.safe_write(folder, file_name(&path), text.as_bytes())?;
        Ok(path)
    }

    /// Write a note and return its path, which changes when the title changed: the file is then renamed to
    /// match (never inside `Sticky`). Creates the file when it does not exist. When the content was written
    /// but the rename failed, the old path is returned.
    pub fn save(&self, path: &str, text: &str) -> Result<String> {
        let (folder, name) = self.locate(path)?;
        if folder == TRASH {
            return Err(Error::Reserved);
        }
        match self.fs.stat(path) {
            Some((_, true)) => return Err(Error::InvalidName),
            Some((size, _)) if size as usize > EDIT_MAX => return Err(Error::TooLarge),
            _ => {}
        }
        if text.len() > EDIT_MAX {
            return Err(Error::TooLarge);
        }
        self.safe_write(folder, name, text.as_bytes())?;
        let want = file_stem(title_of(text));
        if folder == STICKY || stem_matches(stem_of(name), &want) {
            return Ok(String::from(path));
        }
        let renamed = self.unique(folder, &want).and_then(|to| self.fs.rename(path, &to).map(|_| to));
        Ok(renamed.unwrap_or_else(|_| String::from(path)))
    }

    /// Move a note to another folder (`""` is the root) and return its new path. `Sticky` is neither a
    /// source nor a target.
    pub fn move_note(&self, path: &str, folder: &str) -> Result<String> {
        let (from, name) = self.locate(path)?;
        if from == TRASH || from == STICKY {
            return Err(Error::Reserved);
        }
        self.check_target(folder)?;
        if from == folder {
            return Ok(String::from(path));
        }
        let to = self.unique(folder, stem_of(name))?;
        self.fs.rename(path, &to)?;
        Ok(to)
    }

    /// The path of a sticky note that does not exist yet: `Sticky/sticky-NN.md` with the lowest free number.
    pub fn free_sticky(&self) -> Result<String> {
        for n in 1..=STICKY_MAX {
            let path = self.path(STICKY, &sticky_name(n))?;
            if self.fs.stat(&path).is_none() {
                return Ok(path);
            }
        }
        Err(Error::Exists)
    }

    /// Create a sticky note and return its path.
    pub fn create_sticky(&self, text: &str) -> Result<String> {
        if text.len() > EDIT_MAX {
            return Err(Error::TooLarge);
        }
        let path = self.free_sticky()?;
        self.safe_write(STICKY, file_name(&path), text.as_bytes())?;
        Ok(path)
    }

    /// Make a note of a folder or the root a sticky note: it moves to `Sticky` under a sticky name.
    pub fn stick(&self, path: &str) -> Result<String> {
        let (folder, _) = self.locate(path)?;
        if folder == TRASH || folder == STICKY {
            return Err(Error::Reserved);
        }
        if self.fs.stat(path).is_none() {
            return Err(Error::NotFound);
        }
        let to = self.free_sticky()?;
        self.fs.rename(path, &to)?;
        Ok(to)
    }

    /// The reverse of `stick`: move a sticky note to the root, named after its title.
    pub fn unstick(&self, path: &str) -> Result<String> {
        let (folder, _) = self.locate(path)?;
        if folder != STICKY {
            return Err(Error::InvalidName);
        }
        let text = self.load(path)?.text;
        let to = self.unique("", &file_stem(title_of(&text)))?;
        self.fs.rename(path, &to)?;
        Ok(to)
    }

    /// Move a note to the trash and return its path there. Where it came from (`<folder>/<name>`, or
    /// `<name>` for the root) is remembered in a hidden file next to it, `.<name in trash>.from`, written
    /// first so that an interruption loses nothing.
    pub fn trash(&self, path: &str) -> Result<String> {
        let (folder, name) = self.locate(path)?;
        if folder == TRASH {
            return Err(Error::Reserved);
        }
        if self.fs.stat(path).is_none() {
            return Err(Error::NotFound);
        }
        let to = self.unique(TRASH, cut(stem_of(name), STEM_MAX).trim_end())?;
        let from_file = self.from_file(file_name(&to))?;
        self.fs.write(&from_file, path[self.root.len() + 1..].as_bytes())?;
        self.fs.rename(path, &to)?;
        Ok(to)
    }

    /// Move a note out of the trash, back to the folder it was deleted from under the name it had, or to
    /// the root when that folder is gone. Returns the new path (with ` N` added when the name is taken).
    pub fn restore(&self, path: &str) -> Result<String> {
        let (folder, name) = self.locate(path)?;
        if folder != TRASH {
            return Err(Error::InvalidName);
        }
        if self.fs.stat(path).is_none() {
            return Err(Error::NotFound);
        }
        let (mut origin, old_name) = self.origin(name);
        if !matches!(self.fs.stat(&self.dir(&origin)?), Some((_, true))) {
            origin.clear();
        }
        // The old name may not leave room for a save (a file made by something else): keep the trash name.
        let to = self.unique(&origin, stem_of(&old_name)).or_else(|_| self.unique(&origin, stem_of(name)))?;
        self.fs.rename(path, &to)?;
        if let Ok(from_file) = self.from_file(name) {
            let _ = self.fs.remove(&from_file);
        }
        Ok(to)
    }

    /// Remove everything in the trash for good.
    pub fn empty_trash(&self) -> Result<()> {
        let dir = self.dir(TRASH)?;
        let mut result = Ok(());
        for e in self.fs.read_dir(&dir)? {
            if let Err(err) = self.fs.remove(&format!("{dir}/{}", e.name)) {
                result = Err(err);
            }
        }
        result
    }

    /// Create a folder and return its name, which is `name` made safe as a file name.
    pub fn create_folder(&self, name: &str) -> Result<String> {
        let name = self.new_folder_name(name)?;
        self.fs.create_dir(&self.dir(&name)?)?;
        Ok(name)
    }

    /// Rename a folder and return its new name. Notes of this folder that are in the trash will be
    /// restored to the root, because the trash remembers folders by name.
    pub fn rename_folder(&self, old: &str, new: &str) -> Result<String> {
        let old_dir = self.user_folder(old)?;
        let new = self.new_folder_name(new)?;
        // Every note must still fit the path limit under the new name, with room for a save.
        for e in self.fs.read_dir(&old_dir)? {
            self.path(&new, &e.name)?;
        }
        self.fs.rename(&old_dir, &self.dir(&new)?)?;
        Ok(new)
    }

    /// Delete a folder: its notes go to the trash, then the directory is removed. Files that are not notes
    /// are left alone, and the folder then stays with `Error::NotEmpty`.
    pub fn delete_folder(&self, name: &str) -> Result<()> {
        let dir = self.user_folder(name)?;
        for e in self.fs.read_dir(&dir)? {
            let path = format!("{dir}/{}", e.name);
            if e.is_dir {
                continue;
            }
            if is_tmp(&e.name) {
                let _ = self.fs.remove(&path);
            } else if visible(&e.name) {
                self.trash(&path)?;
            }
        }
        self.fs.remove(&dir)
    }

    // ---- paths ----

    /// The directory of a folder (`""` is the root).
    fn dir(&self, folder: &str) -> Result<String> {
        let dir = if folder.is_empty() { self.root.clone() } else { format!("{}/{folder}", self.root) };
        if folder.len() > NAME_MAX || dir.len() > PATH_MAX {
            return Err(Error::PathTooLong);
        }
        Ok(dir)
    }

    /// The path of a note that can also be saved: the name and the path leave room for the temporary file.
    fn path(&self, folder: &str, name: &str) -> Result<String> {
        let path = format!("{}/{name}", self.dir(folder)?);
        if name.len() + TMP_EXTRA > NAME_MAX || path.len() + TMP_EXTRA > PATH_MAX {
            return Err(Error::PathTooLong);
        }
        Ok(path)
    }

    /// The hidden file in the trash that holds the original folder of trashed note `name`.
    fn from_file(&self, name: &str) -> Result<String> {
        let path = format!("{}/.{name}.from", self.dir(TRASH)?);
        if name.len() + 6 > NAME_MAX || path.len() > PATH_MAX {
            return Err(Error::PathTooLong);
        }
        Ok(path)
    }

    /// Split a note path of this store into folder (`""` for the root, or `.trash`) and file name.
    fn locate<'a>(&self, path: &'a str) -> Result<(&'a str, &'a str)> {
        let rel = path.strip_prefix(self.root.as_str()).and_then(|r| r.strip_prefix('/'));
        let rel = rel.ok_or(Error::InvalidName)?;
        let (folder, name) = rel.rsplit_once('/').unwrap_or(("", rel));
        if (!valid_folder(folder) && folder != TRASH) || !visible(name) {
            return Err(Error::InvalidName);
        }
        Ok((folder, name))
    }

    /// Check a folder that is about to receive a note from the Notes app.
    fn check_target(&self, folder: &str) -> Result<()> {
        if !valid_folder(folder) {
            return Err(Error::InvalidName);
        }
        if folder == STICKY {
            return Err(Error::Reserved);
        }
        match self.fs.stat(&self.dir(folder)?) {
            Some((_, true)) => Ok(()),
            _ => Err(Error::NotFound),
        }
    }

    /// The directory of an existing folder the user may rename or delete (not the root, not `Sticky`).
    fn user_folder(&self, name: &str) -> Result<String> {
        if name.is_empty() || !valid_folder(name) {
            return Err(Error::InvalidName);
        }
        if name == STICKY {
            return Err(Error::Reserved);
        }
        let dir = self.dir(name)?;
        match self.fs.stat(&dir) {
            Some((_, true)) => Ok(dir),
            _ => Err(Error::NotFound),
        }
    }

    /// A name for a folder that does not exist yet.
    fn new_folder_name(&self, name: &str) -> Result<String> {
        let name = clean(name);
        if name.is_empty() {
            return Err(Error::InvalidName);
        }
        if name == STICKY {
            return Err(Error::Reserved);
        }
        if self.fs.stat(&self.dir(&name)?).is_some() {
            return Err(Error::Exists);
        }
        Ok(name)
    }

    /// The clash rule: the path of the first free name among `stem.md`, `stem 2.md`, `stem 3.md`, ...
    fn unique(&self, folder: &str, stem: &str) -> Result<String> {
        for n in 1..=CLASH_MAX {
            let name = if n == 1 { format!("{stem}{EXT}") } else { format!("{stem} {n}{EXT}") };
            let path = self.path(folder, &name)?;
            if self.fs.stat(&path).is_none() {
                return Ok(path);
            }
        }
        Err(Error::Exists)
    }

    /// The folder (`""` for the root) and file name a trashed note had. When nothing usable is recorded:
    /// the root and its name in the trash.
    fn origin(&self, name: &str) -> (String, String) {
        let bytes = self.from_file(name).and_then(|p| self.fs.read(&p, PATH_MAX)).unwrap_or_default();
        let rel = core::str::from_utf8(&bytes).unwrap_or("");
        let (folder, old_name) = rel.rsplit_once('/').unwrap_or(("", rel));
        if valid_folder(folder) && visible(old_name) {
            (String::from(folder), String::from(old_name))
        } else {
            (String::new(), String::from(name))
        }
    }

    // ---- reading and writing ----

    /// The size of a file and its first `EDIT_MAX` bytes.
    fn read_bounded(&self, path: &str) -> Result<(u32, Vec<u8>)> {
        match self.fs.stat(path) {
            Some((size, false)) => Ok((size, self.fs.read(path, EDIT_MAX)?)),
            Some(_) => Err(Error::InvalidName),
            None => Err(Error::NotFound),
        }
    }

    /// Safe save: write everything to `.<name>.tmp` in the same directory, then rename it over the target.
    /// The rename replaces the file in one step, so an interruption at any point leaves either the old file
    /// or the new one complete; the leftover temporary file is removed by the next `open`.
    fn safe_write(&self, folder: &str, name: &str, data: &[u8]) -> Result<()> {
        let target = self.path(folder, name)?;
        let tmp = format!("{}/.{name}.tmp", self.dir(folder)?);
        let done = self.fs.write(&tmp, data).and_then(|_| self.flush(&tmp)).and_then(|_| self.fs.rename(&tmp, &target));
        if done.is_err() {
            let _ = self.fs.remove(&tmp);
        }
        done
    }

    /// Make the written data durable before it replaces the old file. The VFS has no fsync for apps yet
    /// (closing a file is all an app can do), so this does nothing: after a power loss right after a save
    /// the note can be the old version, or, if the device reordered writes, damaged. When the VFS gains a
    /// sync call, call it here for the file (and for the directory after the rename in `safe_write`).
    fn flush(&self, _path: &str) -> Result<()> {
        Ok(())
    }

    /// Remove the temporary files an interrupted save left in one folder. Errors are ignored: a leftover
    /// is never listed and the next `open` tries again.
    fn clean_tmp(&self, folder: &str) {
        let Ok(dir) = self.dir(folder) else { return };
        for e in self.fs.read_dir(&dir).unwrap_or_default() {
            if !e.is_dir && is_tmp(&e.name) {
                let _ = self.fs.remove(&format!("{dir}/{}", e.name));
            }
        }
    }

    /// The notes of one folder or of all, sorted; with `needle`, only those that contain it.
    fn scan(&self, folder: Option<&str>, needle: Option<&[char]>) -> Result<Vec<Hit>> {
        let mut hits = Vec::new();
        match folder {
            Some(f) if !valid_folder(f) => return Err(Error::InvalidName),
            Some(f) => self.scan_dir(f, needle, &mut hits)?,
            None => {
                self.scan_dir("", needle, &mut hits)?;
                for f in self.folders()? {
                    self.scan_dir(&f, needle, &mut hits)?;
                }
            }
        }
        sort_hits(&mut hits);
        Ok(hits)
    }

    /// Add the notes of one directory to `out`. A listing reads `HEAD_MAX` bytes of each note, a search up
    /// to `EDIT_MAX`, one note at a time. A note that cannot be read is listed with an empty text.
    fn scan_dir(&self, folder: &str, needle: Option<&[char]>, out: &mut Vec<Hit>) -> Result<()> {
        let dir = self.dir(folder)?;
        let max = if needle.is_some() { EDIT_MAX } else { HEAD_MAX };
        for e in self.fs.read_dir(&dir)? {
            if e.is_dir || !visible(&e.name) {
                continue;
            }
            let path = format!("{dir}/{}", e.name);
            let bytes = self.fs.read(&path, max).unwrap_or_default();
            let text = valid_prefix(&bytes);
            let offset = match needle {
                Some(n) => match find_ci(text, n) {
                    Some(offset) => offset,
                    None => continue,
                },
                None => 0,
            };
            let (title, preview) = title_and_preview(text);
            let title = if title.is_empty() { stem_of(&e.name) } else { title };
            let entry = Entry {
                path,
                folder: String::from(folder),
                title: String::from(cut(title, TITLE_MAX)),
                preview: String::from(preview),
                size: e.size,
                read_only: e.size as usize > EDIT_MAX,
                name: e.name,
            };
            out.push(Hit { entry, offset });
        }
        Ok(())
    }
}
