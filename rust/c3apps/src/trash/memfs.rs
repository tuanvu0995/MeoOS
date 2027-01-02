//! The file system the trash tests run on, kept in memory (tests.rs has the tests).
//!
//! `MemFs` follows the rules of the VFS that matter here: the name and path limits, rename replacing a
//! file and refusing to cross volumes, remove refusing a directory that is not empty. Its `trash` does
//! what the system call is specified to do (docs/system/trash.md), step for step, so the tests cover the whole
//! life of an item. It can lose power: after a chosen number of changes every further change fails.

use super::storage::errno;
use super::*;
use alloc::vec;
use core::cell::{Cell, RefCell};
use std::collections::BTreeMap;

pub const HOME: &str = "/home/u";
pub const UID: u32 = 1000;
pub const USB: &str = "/mnt/usb";
pub const DAY: u32 = 86_400;

/// The build date the tests use as "the clock is set": 2026-12-01.
pub fn build_date() -> u32 {
    info::parse_date("2026-12-01T00:00:00").unwrap()
}

#[derive(Clone, Debug, PartialEq)]
pub enum Node {
    Dir,
    File(Vec<u8>),
    /// A symbolic link. Nothing may look inside: `read_dir` on one fails the test.
    Link,
}

pub struct Volume {
    pub point: &'static str,
    pub read_only: Cell<bool>,
    pub full: Cell<bool>,
}

pub struct MemFs {
    pub nodes: RefCell<BTreeMap<String, Node>>,
    pub volumes: Vec<Volume>,
    /// Local time the next `trash` records.
    pub clock: Cell<u32>,
    /// Changes made so far, and the change at which the power goes (that one and all after it fail).
    pub changes: Cell<usize>,
    pub power_off_at: Cell<usize>,
    /// Fail the next rename only.
    pub fail_rename: Cell<bool>,
    /// Directories that cannot be listed (`read_dir` fails with `ACCES`).
    pub unreadable: RefCell<Vec<String>>,
}

impl MemFs {
    /// `/` with the home directory, and a second volume on `/mnt/usb`.
    pub fn new() -> MemFs {
        let volume = |point| Volume {
            point,
            read_only: Cell::new(false),
            full: Cell::new(false),
        };
        let fs = MemFs {
            nodes: RefCell::new(BTreeMap::new()),
            volumes: vec![volume("/"), volume(USB)],
            clock: Cell::new(build_date() + 10 * DAY),
            changes: Cell::new(0),
            power_off_at: Cell::new(usize::MAX),
            fail_rename: Cell::new(false),
            unreadable: RefCell::new(Vec::new()),
        };
        for dir in ["/", "/home", HOME, "/mnt", USB] {
            fs.nodes.borrow_mut().insert(String::from(dir), Node::Dir);
        }
        fs
    }

    pub fn volume(&self, path: &str) -> &Volume {
        let points: Vec<String> = self.volumes.iter().map(|v| String::from(v.point)).collect();
        let point = volume_of(&points, path);
        self.volumes.iter().find(|v| v.point == point).unwrap()
    }

    pub fn get(&self, path: &str) -> Option<Node> {
        self.nodes.borrow().get(path).cloned()
    }

    pub fn file(&self, path: &str) -> Option<String> {
        match self.get(path) {
            Some(Node::File(data)) => Some(String::from_utf8(data).unwrap()),
            _ => None,
        }
    }

    /// Paths below `dir`, at any depth.
    pub fn below(&self, dir: &str) -> Vec<String> {
        let prefix = join(dir, "");
        self.nodes
            .borrow()
            .keys()
            .filter(|k| k.starts_with(&prefix) && k.len() > prefix.len())
            .cloned()
            .collect()
    }

    /// Test set-up: put a node in place, creating the directories above it. Not counted as a change.
    pub fn add(&self, path: &str, node: Node) {
        let mut nodes = self.nodes.borrow_mut();
        let mut dir = parent(path);
        while dir != "/" {
            nodes.insert(String::from(dir), Node::Dir);
            dir = parent(dir);
        }
        nodes.insert(String::from(path), node);
    }

    pub fn add_file(&self, path: &str, text: &str) {
        self.add(path, Node::File(text.as_bytes().to_vec()));
    }

    /// Every change to the disk passes here first.
    fn change(&self, path: &str, needs_space: bool) -> Io<()> {
        self.changes.set(self.changes.get() + 1);
        if self.changes.get() >= self.power_off_at.get() {
            return Err(errno::IO);
        }
        let v = self.volume(path);
        if v.read_only.get() {
            return Err(errno::ROFS);
        }
        if needs_space && v.full.get() {
            return Err(errno::NOSPC);
        }
        Ok(())
    }

    /// A new entry at `path` is possible: the limits hold and the parent is a directory.
    fn check_new(&self, path: &str) -> Io<()> {
        if path.len() > PATH_MAX || file_name(path).len() > NAME_MAX {
            return Err(errno::NAMETOOLONG);
        }
        match self.get(parent(path)) {
            Some(Node::Dir) => Ok(()),
            Some(_) => Err(errno::NOTDIR),
            None => Err(errno::NOENT),
        }
    }

    /// Exclusive create, as the kernel does it: the name appears first, then the content. Two changes, so
    /// the power can go between them and leave an empty file.
    fn create_new(&self, path: &str, data: &[u8]) -> Io<()> {
        self.check_new(path)?;
        if self.get(path).is_some() {
            return Err(errno::EXIST);
        }
        self.change(path, true)?;
        self.nodes
            .borrow_mut()
            .insert(String::from(path), Node::File(Vec::new()));
        self.change(path, true)?;
        self.nodes
            .borrow_mut()
            .insert(String::from(path), Node::File(data.to_vec()));
        Ok(())
    }

    /// The directory exists afterwards; errors as the system call reports them.
    fn trash_mkdir(&self, path: &str) -> Io<()> {
        match self.get(path) {
            Some(Node::Dir) => Ok(()),
            Some(_) => Err(errno::ROFS),
            None => self.create_dir(path).map_err(|e| {
                if e == errno::NOSPC || e == errno::IO {
                    e
                } else {
                    errno::ROFS
                }
            }),
        }
    }

    /// The `C3_trash` system call, in the step order of docs/system/trash.md.
    fn put(&self, path: &str) -> Io<()> {
        // 1. the item exists; a link is trashed itself, never what it points to
        if !valid_abs(path) {
            return Err(errno::INVAL);
        }
        if self.get(path).is_none() {
            return Err(errno::NOENT);
        }
        // 2. refusals (trash_refused in lib/trashinfo.c)
        let points: Vec<String> = self.volumes.iter().map(|v| String::from(v.point)).collect();
        let mount = volume_of(&points, path);
        let on_home_volume = mount == volume_of(&points, HOME);
        let rest_in = |dir: &str| {
            if dir == "/" {
                Some(&path[1..])
            } else {
                path.strip_prefix(dir).and_then(|r| r.strip_prefix('/'))
            }
        };
        let first = |rest: &str| String::from(rest.split('/').next().unwrap());
        let holds_home = path == HOME || HOME.strip_prefix(path).is_some_and(|r| r.starts_with('/'));
        // the names of trash folders anywhere in the path, and the shared .Trash at the top of the volume
        let trash_name = path.split('/').any(|c| c == HOME_DIR || c.starts_with(VOLUME_PREFIX));
        let in_shared_trash = rest_in(mount).is_some_and(|r| first(r) == ".Trash");
        if path == mount || holds_home || trash_name || in_shared_trash {
            return Err(errno::ACCES);
        }
        // 3. the three directories (trash_dir)
        let dir = if on_home_volume {
            join(HOME, HOME_DIR)
        } else {
            join(mount, &format!("{VOLUME_PREFIX}{UID}"))
        };
        let (files, infos) = (join(&dir, FILES_DIR), join(&dir, INFO_DIR));
        for d in [&dir, &files, &infos] {
            self.trash_mkdir(d)?;
        }
        // 4. reserve a stored name by creating its info file (trash_stored_name, trash_info_text)
        let room = (PATH_MAX - infos.len() - 1).min(NAME_MAX);
        if room < INFO_SUFFIX.len() + 8 {
            return Err(errno::ROFS);
        }
        let recorded = if on_home_volume { path } else { rest_in(mount).unwrap() };
        let text = info_text(recorded, self.clock.get());
        let mut reserved = None;
        for attempt in 1..=999 {
            let stored = stored_name(file_name(path), attempt, room - INFO_SUFFIX.len());
            if self.get(&join(&files, &stored)).is_some() {
                continue;
            }
            match self.create_new(&info_path(&dir, &stored), text.as_bytes()) {
                Ok(()) => {
                    reserved = Some(stored);
                    break;
                }
                Err(errno::EXIST) => {}
                Err(e) => {
                    // the name may be there with nothing in it: take it back
                    let _ = Storage::remove(&self, &info_path(&dir, &stored));
                    return Err(if e == errno::NOSPC || e == errno::IO {
                        e
                    } else {
                        errno::ROFS
                    });
                }
            }
        }
        let stored = reserved.ok_or(errno::EXIST)?;
        // 5. move the item; if that fails, give the name back
        Storage::rename(&self, path, &join(&files, &stored)).inspect_err(|_| {
            let _ = Storage::remove(&self, &info_path(&dir, &stored));
        })
    }
}

/// What `trash_stored_name` in lib/trashinfo.c returns.
fn stored_name(name: &str, attempt: u32, max: usize) -> String {
    let suffix = if attempt > 1 {
        format!(".{attempt}")
    } else {
        String::new()
    };
    format!("{}{suffix}", cut(name, max - suffix.len()))
}

/// What `trash_info_text` in lib/trashinfo.c writes.
pub fn info_text(path: &str, deleted: u32) -> String {
    let mut enc = String::new();
    for &b in path.as_bytes() {
        if b.is_ascii_alphanumeric() || b"-._~/".contains(&b) {
            enc.push(b as char);
        } else {
            enc.push_str(&format!("%{b:02X}"));
        }
    }
    format!("[Trash Info]\nPath={enc}\nDeletionDate={}\n", format_date(deleted))
}

pub fn format_date(t: u32) -> String {
    // civil date from days since 1970 (the reverse of days_from_civil in info.rs)
    let z = (t / DAY) as i64 + 719_468;
    let (era, doe) = (z / 146_097, z % 146_097);
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let (y, d, s) = (
        yoe + era * 400 + if m <= 2 { 1 } else { 0 },
        doy - (153 * mp + 2) / 5 + 1,
        t % DAY,
    );
    format!("{y:04}-{m:02}-{d:02}T{:02}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60)
}

// The trash owns its file system; tests keep a second handle to look at the files and to inject failures.
impl Storage for &MemFs {
    fn volumes(&self) -> Vec<String> {
        self.volumes.iter().map(|v| String::from(v.point)).collect()
    }
    fn trash(&self, path: &str) -> Io<()> {
        self.put(path)
    }
    fn read(&self, path: &str, max: usize) -> Io<Vec<u8>> {
        match self.get(path) {
            Some(Node::File(data)) => Ok(data[..data.len().min(max)].to_vec()),
            Some(_) => Err(-21),
            None => Err(errno::NOENT),
        }
    }
    fn create_dir(&self, path: &str) -> Io<()> {
        self.check_new(path)?;
        if self.get(path).is_some() {
            return Err(errno::EXIST);
        }
        self.change(path, true)?;
        self.nodes.borrow_mut().insert(String::from(path), Node::Dir);
        Ok(())
    }
    fn rename(&self, from: &str, to: &str) -> Io<()> {
        let node = self.get(from).ok_or(errno::NOENT)?;
        self.check_new(to)?;
        if !core::ptr::eq(self.volume(from), self.volume(to)) {
            return Err(errno::XDEV);
        }
        if to.starts_with(&join(from, "")) {
            return Err(errno::INVAL);
        }
        if self.get(to) == Some(Node::Dir) && !self.below(to).is_empty() {
            return Err(errno::NOTEMPTY);
        }
        if self.fail_rename.take() {
            return Err(errno::IO);
        }
        self.change(to, false)?;
        let inside = self.below(from);
        let mut nodes = self.nodes.borrow_mut();
        nodes.remove(from);
        nodes.insert(String::from(to), node);
        for old in inside {
            let n = nodes.remove(&old).unwrap();
            nodes.insert(format!("{to}{}", &old[from.len()..]), n);
        }
        Ok(())
    }
    fn remove(&self, path: &str) -> Io<()> {
        if self.get(path).is_none() {
            return Err(errno::NOENT);
        }
        if !self.below(path).is_empty() {
            return Err(errno::NOTEMPTY);
        }
        self.change(path, false)?;
        self.nodes.borrow_mut().remove(path);
        Ok(())
    }
    fn read_dir(&self, path: &str) -> Io<Vec<DirEntry>> {
        if self.unreadable.borrow().iter().any(|p| p == path) {
            return Err(errno::ACCES);
        }
        match self.get(path) {
            Some(Node::Dir) => {}
            Some(Node::Link) => panic!("followed the symbolic link {path}"),
            Some(_) => return Err(errno::NOTDIR),
            None => return Err(errno::NOENT),
        }
        let nodes = self.nodes.borrow();
        let children = self.below(path).into_iter().filter(|p| parent(p) == path);
        Ok(children
            .map(|p| match &nodes[&p] {
                Node::File(data) => DirEntry {
                    name: String::from(file_name(&p)),
                    size: data.len() as u64,
                    is_dir: false,
                },
                node => DirEntry {
                    name: String::from(file_name(&p)),
                    size: 0,
                    is_dir: *node == Node::Dir,
                },
            })
            .collect())
    }
    fn stat(&self, path: &str) -> Option<(u64, bool)> {
        self.get(path).map(|n| match n {
            Node::File(data) => (data.len() as u64, false),
            n => (0, n == Node::Dir),
        })
    }
}
