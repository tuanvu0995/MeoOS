//! Extracts an archive into a folder, one step at a time.
//!
//! Nothing outside the destination is ever touched: names go through `safe_path`, and no link is ever created that
//! a later entry could be written through. What is unsafe is skipped and reported.

use crate::fs::{free_path, Fs};
use crate::io::{Error, Result, CHUNK};
use crate::name::{archive_stem, cut, join, safe_path, Unsafe, MAX_NAME};
use crate::reader::Reader;
use crate::{Entry, Kind, Progress};
use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

/// Where the entries go.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Place {
    /// For a double-click: everything is unpacked into a hidden folder first. When all went well, a single top item
    /// moves to the destination as it is; several items stay together in a folder named after the archive. A name
    /// that is taken gets a number. After an error or Cancel nothing is left.
    Tidy,
    /// For commands: entries go straight into the destination and into folders that exist there. Each file is
    /// complete or absent. Existing files are replaced only when `overwrite` is set, and otherwise skipped.
    Merge { overwrite: bool },
}

#[derive(Clone, Debug)]
pub struct ExtractOptions {
    pub place: Place,
    /// Makes the hidden name unique, such as the process id.
    pub tag: u32,
    /// The most data to write: the free space of the destination, less a reserve.
    pub max_bytes: u64,
    /// The most files and folders to create.
    pub max_entries: u64,
    /// The longest file name the file system takes, in bytes.
    pub max_name: usize,
    /// Take only what lies in this folder of the archive, and leave the folder's own path out of the names. A clean
    /// path as `safe_path` gives it; empty for the whole archive.
    pub within: String,
    /// The files and folders of `within` to take, by name; empty takes all.
    pub only: Vec<String>,
}

impl ExtractOptions {
    /// The path below the destination for the entry at `path`, or `None` when it was not asked for.
    fn selected<'a>(&self, path: &'a str) -> Option<&'a str> {
        let rest = match self.within.as_str() {
            "" => path,
            within => path.strip_prefix(within)?.strip_prefix('/')?,
        };
        let top = rest.split('/').next().unwrap_or(rest);
        (self.only.is_empty() || self.only.iter().any(|name| name == top)).then_some(rest)
    }
}

impl Default for ExtractOptions {
    fn default() -> Self {
        ExtractOptions {
            place: Place::Tidy,
            tag: 0,
            max_bytes: u64::MAX,
            max_entries: 1_000_000,
            max_name: MAX_NAME,
            within: String::new(),
            only: Vec::new(),
        }
    }
}

/// The first bytes of an AppleDouble file: what macOS tar stores beside a file to keep its Mac attributes.
const APPLE_DOUBLE: [u8; 4] = [0x00, 0x05, 0x16, 0x07];

/// How many skipped entries are kept by name; `skipped_count` counts all.
const MAX_REPORTED: usize = 100;

pub struct Extract<'a, F: Fs> {
    reader: Reader<'a>,
    options: ExtractOptions,
    dest: String,
    archive_name: String,
    /// Tidy: the hidden folder. Merge: the destination.
    root: String,
    state: State<F::File>,
    /// The folder made or checked last, relative to `root`; most entries share it with the one before.
    parent: String,
    buf: Vec<u8>,
    written: u64,
    created: u64,
    entries: u64,
    current: String,
    skipped: Vec<(String, Unsafe)>,
    skipped_count: u64,
}

enum State<File> {
    Start,
    /// Between entries.
    Next,
    /// Writing to `path`; `target` is the final path when it differs.
    Writing {
        file: File,
        path: String,
        target: Option<String>,
    },
    Done(String),
    /// Ended by an error or by `cancel`.
    Stopped,
}

impl<'a, F: Fs> Extract<'a, F> {
    /// `dest` is an existing folder, `archive_name` the archive's file name without folders.
    pub fn new(reader: Reader<'a>, dest: &str, archive_name: &str, options: ExtractOptions) -> Self {
        let root = match options.place {
            Place::Tidy => hidden(dest, options.tag),
            Place::Merge { .. } => String::from(dest),
        };
        Extract {
            reader,
            options,
            dest: String::from(dest),
            archive_name: String::from(archive_name),
            root,
            state: State::Start,
            parent: String::new(),
            buf: vec![0; CHUNK],
            written: 0,
            created: 0,
            entries: 0,
            current: String::new(),
            skipped: Vec::new(),
            skipped_count: 0,
        }
    }

    /// Does a small piece of work; true when finished. After an error everything unfinished has been removed.
    pub fn step(&mut self, fs: &mut F) -> Result<bool> {
        let result = self.advance(fs);
        if result.is_err() {
            // the first error is the one worth reporting
            let _ = self.cancel(fs);
        }
        result
    }

    /// Stops and removes what is unfinished: in `Tidy` everything, in `Merge` the current file.
    pub fn cancel(&mut self, fs: &mut F) -> Result<()> {
        match core::mem::replace(&mut self.state, State::Stopped) {
            State::Done(path) => {
                self.state = State::Done(path);
                Ok(())
            }
            State::Start | State::Stopped => Ok(()),
            State::Writing { file, path, .. } if self.options.place != Place::Tidy => {
                drop(file);
                fs.remove_all(&path)
            }
            state => {
                drop(state); // closes the file
                if self.options.place == Place::Tidy {
                    fs.remove_all(&self.root)
                } else {
                    Ok(())
                }
            }
        }
    }

    /// What was created, when finished: in `Tidy` the one new item, in `Merge` the destination.
    pub fn result(&self) -> Option<&str> {
        match &self.state {
            State::Done(path) => Some(path),
            _ => None,
        }
    }

    pub fn progress(&self) -> Progress {
        let total_bytes = self.reader.size();
        let done = matches!(self.state, State::Done(_));
        let bytes = if done { total_bytes.unwrap_or(0) } else { self.reader.position() };
        Progress { bytes, total_bytes, entries: self.entries, total_entries: self.reader.entries() }
    }

    /// The name of the entry taken last, as the archive gives it; it may have been skipped.
    pub fn current(&self) -> &str {
        &self.current
    }

    /// Entries that were not extracted, with the reason: the first 100, names cut to 255 bytes.
    pub fn skipped(&self) -> &[(String, Unsafe)] {
        &self.skipped
    }

    pub fn skipped_count(&self) -> u64 {
        self.skipped_count
    }

    fn advance(&mut self, fs: &mut F) -> Result<bool> {
        match &mut self.state {
            State::Done(_) | State::Stopped => return Ok(true),
            State::Start => {
                if self.options.place == Place::Tidy {
                    fs.create_dir(&self.root)?;
                }
                self.state = State::Next;
            }
            State::Next => {
                if self.reader.skip()? {
                    match self.reader.next_entry()? {
                        Some(entry) => self.entry(fs, &entry)?,
                        None => self.state = State::Done(self.place(fs)?),
                    }
                }
            }
            State::Writing { file, .. } => {
                let n = self.reader.read(&mut self.buf)?;
                self.written += n as u64;
                if self.written > self.options.max_bytes {
                    return Err(Error::NoSpace);
                }
                if n > 0 {
                    fs.write_all(file, &self.buf[..n])?;
                } else {
                    self.close(fs)?;
                }
            }
        }
        Ok(matches!(self.state, State::Done(_)))
    }

    fn entry(&mut self, fs: &mut F, entry: &Entry) -> Result<()> {
        self.entries += 1;
        self.current.clone_from(&entry.name);
        let path = match safe_path(&entry.name, self.options.max_name) {
            // "./" stands for the destination itself
            Err(Unsafe::Outside) if entry.name.trim_end_matches('/') == "." => return Ok(()),
            // of a part of an archive only what was asked for is reported
            Err(_) if !self.options.within.is_empty() || !self.options.only.is_empty() => return Ok(()),
            Err(why) => return self.skip(entry, why),
            Ok(path) => path,
        };
        let path = match self.options.selected(&path) {
            None => return Ok(()),
            Some(_) if !matches!(entry.kind, Kind::File | Kind::Dir) => return self.skip(entry, Unsafe::Special),
            Some(path) => String::from(path),
        };
        // macOS puts file attributes of its own there
        if self.options.place == Place::Tidy && path.split('/').next() == Some("__MACOSX") {
            return Ok(());
        }
        if entry.kind == Kind::Dir {
            return if self.make_dirs(fs, &path)? { Ok(()) } else { self.skip(entry, Unsafe::Duplicate) };
        }
        if entry.encrypted {
            return Err(Error::Encrypted);
        }
        if self.written.saturating_add(entry.size.unwrap_or(0)) > self.options.max_bytes {
            return Err(Error::NoSpace);
        }
        // The start of the data, when it had to be looked at before creating the file.
        let mut head = [0; APPLE_DOUBLE.len()];
        let mut seen = 0;
        let (folder, file_name) = path.rsplit_once('/').unwrap_or(("", &path));
        if self.options.place == Place::Tidy && file_name.starts_with("._") {
            while seen < head.len() {
                match self.reader.read(&mut head[seen..])? {
                    0 => break,
                    n => seen += n,
                }
            }
            if head == APPLE_DOUBLE {
                return Ok(());
            }
        }
        if !self.make_dirs(fs, folder)? {
            return self.skip(entry, Unsafe::Duplicate);
        }
        let target = join(&self.root, &path);
        let (path, target) = match self.options.place {
            Place::Tidy => (target, None),
            Place::Merge { overwrite } => {
                if fs.stat(&target)?.is_some_and(|there| !overwrite || there.kind == Kind::Dir) {
                    return self.skip(entry, Unsafe::Duplicate);
                }
                (hidden(&join(&self.root, folder), self.options.tag), Some(target))
            }
        };
        let mut file = match fs.create(&path, entry.executable) {
            Err(Error::Exists) if target.is_none() => return self.skip(entry, Unsafe::Duplicate),
            file => file?,
        };
        if seen > 0 {
            self.written += seen as u64;
            fs.write_all(&mut file, &head[..seen])?;
        }
        self.state = State::Writing { file, path, target };
        self.count_created()
    }

    /// Creates `path` below the root, with the folders on the way. False when a file is in the way.
    fn make_dirs(&mut self, fs: &mut F, path: &str) -> Result<bool> {
        if path == self.parent {
            return Ok(true);
        }
        let mut full = self.root.clone();
        for part in path.split('/').filter(|p| !p.is_empty()) {
            full = join(&full, part);
            match fs.stat(&full)? {
                Some(there) if there.kind == Kind::Dir => {}
                Some(_) => return Ok(false),
                None => {
                    self.count_created()?;
                    fs.create_dir(&full)?;
                }
            }
        }
        self.parent = String::from(path);
        Ok(true)
    }

    fn count_created(&mut self) -> Result<()> {
        self.created += 1;
        if self.created > self.options.max_entries {
            Err(Error::TooMany("entries"))
        } else {
            Ok(())
        }
    }

    fn close(&mut self, fs: &mut F) -> Result<()> {
        if let State::Writing { file, path, target } = core::mem::replace(&mut self.state, State::Next) {
            drop(file);
            if let Some(target) = target {
                if let Err(e) = fs.rename(&path, &target) {
                    let _ = fs.remove_all(&path);
                    return Err(e);
                }
            }
        }
        Ok(())
    }

    fn skip(&mut self, entry: &Entry, why: Unsafe) -> Result<()> {
        self.skipped_count += 1;
        if self.skipped.len() < MAX_REPORTED {
            self.skipped.push((String::from(cut(&entry.name, MAX_NAME)), why));
        }
        Ok(())
    }

    /// Moves the finished files to their place.
    fn place(&mut self, fs: &mut F) -> Result<String> {
        if self.options.place != Place::Tidy {
            return Ok(self.dest.clone());
        }
        let items = fs.read_dir(&self.root)?;
        let max = self.options.max_name;
        if let [item] = &items[..] {
            let to = free_path(fs, &self.dest, &item.name, item.kind == Kind::Dir, max)?;
            fs.rename(&join(&self.root, &item.name), &to)?;
            let _ = fs.remove_all(&self.root); // the result is in place; an empty hidden folder does no harm
            return Ok(to);
        }
        let name = archive_stem(&self.archive_name).unwrap_or(&self.archive_name);
        let to = free_path(fs, &self.dest, name, true, max)?;
        fs.rename(&self.root, &to)?;
        Ok(to)
    }
}

/// The hidden name for unfinished work in `dir`.
fn hidden(dir: &str, tag: u32) -> String {
    join(dir, &format!(".extract-{tag}"))
}
