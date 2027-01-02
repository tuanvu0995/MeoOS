//! The system-wide Trash, as apps use it: put an item in, list what is there, restore, delete for good,
//! empty, and remove what is older than a limit. The layout on disk follows the freedesktop.org Trash
//! specification 1.0 and is described in docs/system/trash.md together with the order of every step; change both
//! together.
//!
//! Putting an item in is done by the kernel in one system call (`trash`), so that an installed app can
//! trash a file without ever seeing the trash folders. Everything else here works on those folders through
//! the `Storage` trait and is for system apps (Files, the cleaning service). No drawing and no state: every
//! call reads the disk, and all of it is tested on the host (`tools/test-trash.sh`).
//!
//! Times are local time in seconds since 1970 (`time_now()` shifted by the time zone), because that is what
//! the info file holds. The age of an item comes only from its info file, never from the file system.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

pub mod clean;
mod info;
#[cfg(test)]
mod memfs;
mod storage;
#[cfg(test)]
mod tests;
#[cfg(test)]
mod tests_cleanup;
#[cfg(test)]
mod tests_info;
#[cfg(test)]
mod tests_power;

#[cfg(not(test))]
pub use storage::KernelFs;
pub use storage::{DirEntry, Io, Result, Storage, TrashError};

/// Longest file or directory name, in bytes (`VNAME_MAX - 1` in include/vfs.h).
pub const NAME_MAX: usize = 255;
/// Longest absolute path, in bytes (`VPATH_MAX - 1` in include/vfs.h).
pub const PATH_MAX: usize = 1023;

// The names below are the ones in include/trashinfo.h.
const HOME_DIR: &str = ".trash";
const VOLUME_PREFIX: &str = ".Trash-";
const FILES_DIR: &str = "files";
const INFO_DIR: &str = "info";
const INFO_SUFFIX: &str = ".trashinfo";
/// Bytes read from an info file: the longest path with every byte escaped, and the two fixed lines.
const INFO_MAX: usize = 3 * PATH_MAX + 64;
/// Highest number tried when a restored item needs a new name (`name 2.txt` .. `name 999.txt`).
const CLASH_MAX: u32 = 999;
const SECS_PER_DAY: u64 = 86_400;

/// One item in a trash.
#[derive(Clone, Debug, PartialEq)]
pub struct Item {
    /// Mount point of the volume whose trash holds the item.
    pub volume: String,
    /// Its name in the trash. With `volume` this identifies the item.
    pub stored: String,
    /// Absolute path it was deleted from; `None` when the info file is missing or damaged.
    pub original: Option<String>,
    /// When it was deleted, in local time as written in the info file; `None` when that is missing or
    /// damaged. May be wrong if the clock was: use `age_secs` to judge it.
    pub deleted: Option<u32>,
    pub is_dir: bool,
    /// Bytes; 0 for a directory.
    pub size: u64,
}

impl Item {
    /// The name to show: the one the item had, or its name in the trash when that is not known.
    pub fn name(&self) -> &str {
        self.original.as_deref().map_or(&self.stored, file_name)
    }

    /// Seconds since the item was deleted. `None` (age unknown) when there is no date, or the date is
    /// before `min_valid` (the clock was not set: pass the build date) or after `now`.
    pub fn age_secs(&self, now: u32, min_valid: u32) -> Option<u32> {
        self.deleted.filter(|&d| d >= min_valid && d <= now).map(|d| now - d)
    }
}

/// Move one item to the trash of its volume. `path` is absolute. This is what every app calls, sandboxed
/// or not; on `can_delete_instead()` the app may offer to delete the item for good.
#[cfg(not(test))]
pub fn trash(path: &str) -> core::result::Result<(), TrashError> {
    KernelFs.trash(path).map_err(TrashError::from_errno)
}

/// The trashes of one user: the one in the home directory and one on every other volume.
pub struct Trash<F: Storage> {
    fs: F,
    home: String,
    uid: u32,
}

impl<F: Storage> Trash<F> {
    /// `home` is the user's home directory (absolute), `uid` the user's id.
    pub fn new(fs: F, home: &str, uid: u32) -> Self {
        Trash {
            fs,
            home: String::from(home),
            uid,
        }
    }

    /// Move one item to the trash of its volume (see the free function `trash`).
    pub fn trash(&self, path: &str) -> Result<()> {
        self.fs.trash(path).map_err(TrashError::from_errno)
    }

    /// Everything in this user's trashes, in no particular order. An info file whose item is gone (the
    /// rest of an interrupted operation) is removed on the way; an item without a usable info file
    /// is listed with `original` and `deleted` empty.
    pub fn list(&self) -> Vec<Item> {
        let mut out = Vec::new();
        for (volume, dir) in self.dirs() {
            let (files, infos) = (join(&dir, FILES_DIR), join(&dir, INFO_DIR));
            // A link in the place of a trash folder is not followed (stat does not follow).
            if [&dir, &files]
                .iter()
                .any(|d| !matches!(self.fs.stat(d), Some((_, true))))
            {
                continue;
            }
            let entries = self.fs.read_dir(&files).unwrap_or_default();
            for e in &entries {
                let data = self.fs.read(&info_path(&dir, &e.name), INFO_MAX).unwrap_or_default();
                let (recorded, deleted) = info::parse(&data);
                let original = recorded.and_then(|p| resolve(&volume, &p));
                out.push(Item {
                    volume: volume.clone(),
                    stored: e.name.clone(),
                    original,
                    deleted,
                    is_dir: e.is_dir,
                    size: e.size,
                });
            }
            if matches!(self.fs.stat(&infos), Some((_, true))) {
                for i in self.fs.read_dir(&infos).unwrap_or_default() {
                    let orphan = i
                        .name
                        .strip_suffix(INFO_SUFFIX)
                        .is_some_and(|s| !entries.iter().any(|e| e.name == s));
                    if orphan {
                        let _ = self.fs.remove(&join(&infos, &i.name));
                    }
                }
            }
        }
        out
    }

    /// Move an item back to where it was deleted from and return the path it now has. Missing parent
    /// folders are created. If something has taken its place it gets a free name next to it
    /// (`name 2.ext`). An item whose origin is not known goes to the home directory.
    pub fn restore(&self, item: &Item) -> Result<String> {
        let dir = self.item_dir(item)?;
        let from = join(&join(&dir, FILES_DIR), &item.stored);
        let (_, is_dir) = self.fs.stat(&from).ok_or(TrashError::NotFound)?;
        self.same_item(&dir, item)?;
        let mut to = item.original.clone().unwrap_or_else(|| join(&self.home, &item.stored));
        if !valid_abs(&to) {
            return Err(TrashError::InvalidPath);
        }
        self.make_dirs(parent(&to))?;
        // rename would replace a file that is there, so look first.
        if self.fs.stat(&to).is_some() {
            to = self.free_name(&to, is_dir)?;
        }
        self.fs.rename(&from, &to).map_err(TrashError::from_errno)?;
        // If this is interrupted, list() removes the info file.
        let _ = self.fs.remove(&info_path(&dir, &item.stored));
        Ok(to)
    }

    /// Delete one item for good: the item with everything in it, then its info file. Safe to call again
    /// after it was interrupted.
    pub fn delete(&self, item: &Item) -> Result<()> {
        let dir = self.item_dir(item)?;
        let path = join(&join(&dir, FILES_DIR), &item.stored);
        let there = self.fs.stat(&path);
        // Nothing left at all is a delete that was already done.
        if there.is_some() || self.fs.stat(&info_path(&dir, &item.stored)).is_some() {
            self.same_item(&dir, item)?;
        }
        match there {
            Some((_, true)) => self.remove_tree(path)?,
            Some(_) => self.remove(&path)?,
            None => {}
        }
        self.remove(&info_path(&dir, &item.stored))
    }

    /// Delete everything in this user's trashes for good and return how many items went. It goes on after
    /// a failure and returns the first error.
    pub fn empty(&self) -> Result<usize> {
        self.delete_where(|_| true)
    }

    /// Delete the items that were deleted more than `max_age_days` days ago and return how many went.
    /// Does nothing while `now` is before `min_valid` (the clock is not set), and never touches an item
    /// whose age is unknown (`Item::age_secs`).
    pub fn purge(&self, now: u32, max_age_days: u32, min_valid: u32) -> Result<usize> {
        if now < min_valid {
            return Ok(0);
        }
        let limit = max_age_days as u64 * SECS_PER_DAY;
        self.delete_where(|i| i.age_secs(now, min_valid).is_some_and(|age| age as u64 > limit))
    }

    /// Bytes of all files in this user's trashes, with what is inside trashed folders (`Item::size` leaves
    /// that out). Info files are not counted. It walks every folder, so it is slower than `list`; a folder
    /// that cannot be read is left out, and a symbolic link is never entered.
    pub fn total_size(&self) -> u64 {
        let mut total = 0;
        let mut todo: Vec<String> = self.dirs().iter().map(|(_, dir)| join(dir, FILES_DIR)).collect();
        // A link in the place of a trash folder is not followed (stat does not follow).
        todo.retain(|files| {
            [parent(files), files]
                .iter()
                .all(|d| matches!(self.fs.stat(d), Some((_, true))))
        });
        while let Some(dir) = todo.pop() {
            for e in self.fs.read_dir(&dir).unwrap_or_default() {
                if e.is_dir {
                    todo.push(join(&dir, &e.name));
                } else {
                    total += e.size;
                }
            }
        }
        total
    }

    fn delete_where(&self, pick: impl Fn(&Item) -> bool) -> Result<usize> {
        let (mut count, mut first) = (0, None);
        for item in self.list().iter().filter(|i| pick(i)) {
            match self.delete(item) {
                Ok(()) => count += 1,
                Err(e) => first = first.or(Some(e)),
            }
        }
        first.map_or(Ok(count), Err)
    }

    /// Every (mount point, trash folder) of this user. The folders may not exist.
    fn dirs(&self) -> Vec<(String, String)> {
        let volumes = self.fs.volumes();
        let home_volume = volume_of(&volumes, &self.home);
        let mut out = alloc::vec![(String::from(home_volume), join(&self.home, HOME_DIR))];
        for v in volumes.iter().filter(|v| v.as_str() != home_volume) {
            out.push((v.clone(), join(v, &format!("{VOLUME_PREFIX}{}", self.uid))));
        }
        out
    }

    /// Where the trash keeps the item itself.
    pub fn stored_path(&self, item: &Item) -> Result<String> {
        Ok(join(&join(&self.item_dir(item)?, FILES_DIR), &item.stored))
    }

    /// The trash folder an item is in.
    fn item_dir(&self, item: &Item) -> Result<String> {
        if item.stored.is_empty() || item.stored.contains('/') || item.stored == "." || item.stored == ".." {
            return Err(TrashError::InvalidPath);
        }
        self.dirs()
            .into_iter()
            .find(|(v, _)| *v == item.volume)
            .map(|(_, d)| d)
            .ok_or(TrashError::NotFound)
    }

    /// Is what the trash holds under `item.stored` still the item that was listed? A stored name is used
    /// again once it is free, so a list that was read earlier may name a newer item: that is `NotFound`.
    fn same_item(&self, dir: &str, item: &Item) -> Result<()> {
        let data = self.fs.read(&info_path(dir, &item.stored), INFO_MAX).unwrap_or_default();
        let (_, deleted) = info::parse(&data);
        let other_kind = self
            .fs
            .stat(&join(&join(dir, FILES_DIR), &item.stored))
            .is_some_and(|(_, is_dir)| is_dir != item.is_dir);
        if other_kind || deleted != item.deleted {
            return Err(TrashError::NotFound);
        }
        Ok(())
    }

    /// Create `dir` and the folders above it that are missing.
    fn make_dirs(&self, dir: &str) -> Result<()> {
        let mut end = 0;
        while end < dir.len() {
            end = dir[end + 1..].find('/').map_or(dir.len(), |i| end + 1 + i);
            match self.fs.stat(&dir[..end]) {
                Some((_, true)) => {}
                Some(_) => return Err(TrashError::Io(storage::errno::NOTDIR)),
                None => match self.fs.create_dir(&dir[..end]) {
                    Ok(()) | Err(storage::errno::EXIST) => {}
                    Err(e) => return Err(TrashError::from_errno(e)),
                },
            }
        }
        Ok(())
    }

    /// A path next to `taken` that nothing has: `name 2.ext`, `name 3.ext`, ... (a folder keeps its dots:
    /// `name.d 2`). The name is cut to fit `NAME_MAX`.
    fn free_name(&self, taken: &str, is_dir: bool) -> Result<String> {
        let (dir, name) = (parent(taken), file_name(taken));
        let dot = if is_dir {
            None
        } else {
            name.rfind('.').filter(|&i| i > 0 && name.len() - i <= 16)
        };
        let (stem, ext) = name.split_at(dot.unwrap_or(name.len()));
        for n in 2..=CLASH_MAX {
            let tail = format!(" {n}{ext}");
            let path = join(dir, &format!("{}{tail}", cut(stem, NAME_MAX - tail.len())));
            if path.len() > PATH_MAX {
                return Err(TrashError::PathTooLong);
            }
            if self.fs.stat(&path).is_none() {
                return Ok(path);
            }
        }
        Err(TrashError::Exists)
    }

    /// Remove a file or an empty directory; one that is already gone is fine.
    fn remove(&self, path: &str) -> Result<()> {
        match self.fs.remove(path) {
            Ok(()) | Err(storage::errno::NOENT) => Ok(()),
            Err(e) => Err(TrashError::from_errno(e)),
        }
    }

    /// Remove a directory and everything in it. A symbolic link is removed, never entered. No recursion:
    /// the stack holds the path being emptied.
    fn remove_tree(&self, root: String) -> Result<()> {
        if let Some(done) = self.fs.remove_held(&root) {
            return match done {
                Ok(()) | Err(storage::errno::NOENT) => Ok(()),
                Err(e) => Err(TrashError::from_errno(e)),
            };
        }
        let mut stack = alloc::vec![root];
        while let Some(dir) = stack.last() {
            let mut deeper = None;
            for e in self.fs.read_dir(dir).map_err(TrashError::from_errno)? {
                let path = join(dir, &e.name);
                if e.is_dir {
                    deeper = Some(path);
                    break;
                }
                self.remove(&path)?;
            }
            match deeper {
                Some(path) => stack.push(path),
                None => {
                    self.remove(dir)?;
                    stack.pop();
                }
            }
        }
        Ok(())
    }
}

fn info_path(trash_dir: &str, stored: &str) -> String {
    join(&join(trash_dir, INFO_DIR), &format!("{stored}{INFO_SUFFIX}"))
}

/// The absolute path for the `Path=` value of an info file in the trash of `volume`: an absolute path as it
/// is, a relative one under the mount point. `None` when it is not a clean path (`..` could point anywhere).
fn resolve(volume: &str, recorded: &str) -> Option<String> {
    let path = if recorded.starts_with('/') {
        String::from(recorded)
    } else {
        join(volume, recorded)
    };
    valid_abs(&path).then_some(path)
}

/// The mount point of the volume `path` is on: the longest one that is a prefix of it.
fn volume_of<'a>(volumes: &'a [String], path: &str) -> &'a str {
    let holds = |v: &str| v == "/" || path == v || path.strip_prefix(v).is_some_and(|r| r.starts_with('/'));
    volumes
        .iter()
        .map(String::as_str)
        .filter(|v| holds(v))
        .max_by_key(|v| v.len())
        .unwrap_or("/")
}

/// Absolute and normalized, and not `/` itself.
fn valid_abs(path: &str) -> bool {
    path.len() > 1 && path.starts_with('/') && path[1..].split('/').all(|c| !c.is_empty() && c != "." && c != "..")
}

fn join(dir: &str, name: &str) -> String {
    if dir.ends_with('/') {
        format!("{dir}{name}")
    } else {
        format!("{dir}/{name}")
    }
}

/// The directory of an absolute, normalized path: parent("/a/b") = "/a", parent("/a") = "/".
fn parent(path: &str) -> &str {
    match path.rfind('/') {
        Some(0) | None => "/",
        Some(i) => &path[..i],
    }
}

fn file_name(path: &str) -> &str {
    &path[path.rfind('/').map_or(0, |i| i + 1)..]
}

/// The longest start of `s` that is at most `max` bytes and ends between two characters.
fn cut(s: &str, max: usize) -> &str {
    let mut end = s.len().min(max);
    while !s.is_char_boundary(end) {
        end -= 1;
    }
    &s[..end]
}
