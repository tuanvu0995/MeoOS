//! The engine of copy and move, without any user interface (host test: tools/test_copyjob.rs). One job per
//! paste; the caller calls `step` until it is done and answers the name clashes it reports.
//!
//! What it guarantees:
//! - Nothing is overwritten or deleted without an answer. A file is written under a temporary name and gets
//!   its real name only when it is complete and flushed; replacing removes the old file only then.
//! - A move on one drive is a rename. Across drives a source file is removed only after its copy is complete,
//!   flushed and in place. Before an original goes, what was made for it (folders too) is stored, whichever
//!   drive it was made on.
//! - Cancel removes the half-written file and nothing else.
//! - A folder is never copied or moved into itself.
//! - "Replace" for a folder that exists merges into it: nothing that only the old folder holds is touched.

use meokit::partname::part_name;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// Bytes moved by one step.
pub const CHUNK: usize = 65536;
/// Folders nested deeper than this are not followed.
pub const MAX_DEPTH: u32 = 16;
/// Longest file name, in bytes (`VNAME_MAX - 1` in include/vfs.h).
const NAME_BYTES: usize = 255;

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Stat {
    pub is_dir: bool,
    /// A symbolic link: it can be renamed, not copied.
    pub is_link: bool,
    pub size: u64,
}

/// What the engine needs of a file system. `create_new` and `rename` must never replace something that
/// exists; errors are messages for the user.
pub trait Disk {
    fn stat(&mut self, path: &str) -> Option<Stat>;
    fn list(&mut self, dir: &str) -> Result<Vec<(String, Stat)>, String>;
    /// Where the folder `dir` really is: its path with no symbolic link in it. Two paths that name one place
    /// give the same answer. A disk without links answers `dir`. `None`: it cannot be told.
    fn real_folder(&mut self, dir: &str) -> Option<String> {
        Some(String::from(dir))
    }
    /// Where `path` leads, every link at its end followed too. `None`: nowhere, or it cannot be told.
    fn real_path(&mut self, _path: &str) -> Option<String> {
        None
    }
    /// The drive a path is on: a rename works only within one.
    fn drive(&mut self, path: &str) -> u32;
    fn make_dir(&mut self, path: &str) -> Result<(), String>;
    /// Give `from` the name `to`, which is free.
    fn rename(&mut self, from: &str, to: &str) -> Result<(), String>;
    /// The same onto a file or link that is there, which is gone in the same step; on failure both stay.
    fn replace(&mut self, from: &str, to: &str) -> Result<(), String>;
    /// Remove a file or an empty folder.
    fn remove(&mut self, path: &str) -> Result<(), String>;
    fn read_at(&mut self, path: &str, offset: u64, buf: &mut [u8]) -> Result<usize, String>;
    /// Create an empty file; an error when the name is taken.
    fn create_new(&mut self, path: &str) -> Result<(), String>;
    fn append(&mut self, path: &str, data: &[u8]) -> Result<(), String>;
    /// Return when what was written to the file is on the disk.
    fn sync(&mut self, path: &str) -> Result<(), String>;
    /// Done writing the file, without waiting for the disk.
    fn close(&mut self, path: &str);
    /// Have everything written so far to the drive of `file` stored: its volume, not the file alone. `None`
    /// while that is going on (ask again); it must not hold the caller up for long.
    fn settle(&mut self, file: &str) -> Option<Result<(), String>>;
}

/// A name that is taken at the destination.
#[derive(Clone, Debug, PartialEq)]
pub struct Clash {
    pub from: String,
    pub to: String,
    pub is_dir: bool,
    /// False when one is a file and the other a folder, or both are the same item: only skip or keep both.
    pub can_replace: bool,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Answer {
    Skip,
    KeepBoth,
    Replace,
}

#[derive(Clone, Debug, PartialEq)]
pub enum Status {
    Working,
    /// Waiting for `answer`.
    Asking(Clash),
    Done,
    /// Stopped by an error; what was finished before it stays.
    Failed(String),
    Cancelled,
}

enum Task {
    /// Add up the bytes under a folder.
    Measure(String, u32),
    /// Copy or move one item. `merge`: the destination folder exists and was approved.
    Item { from: String, to: String, depth: u32, answer: Option<Answer> },
    /// After the contents of a moved folder: remove it if nothing stayed in it.
    Leave(String),
}

/// A file that is being written.
struct Writing {
    from: String,
    to: String,
    temp: String,
    offset: u64,
    replace: bool,
}

pub struct Job {
    cut: bool,
    drive: u32,
    /// The destination folder as it really lies.
    folder: String,
    /// What was made may not be stored yet.
    unsettled: bool,
    /// An original on another drive has been moved from: the destination is waited for, also the system's.
    leaving: bool,
    /// The last file the job put there, to name the volume to `settle` by; else one made for that.
    written: Option<String>,
    marker: Option<String>,
    /// The next one last.
    tasks: Vec<Task>,
    writing: Option<Writing>,
    /// The block being moved; kept from one piece to the next.
    buf: Vec<u8>,
    status: Status,
    /// The answer for all further clashes.
    for_all: Option<Answer>,
    pub bytes_total: u64,
    pub bytes_done: u64,
    /// The names the pasted items got in the destination folder.
    pub placed: Vec<String>,
    /// How many items the job was given, and how many of them are completely done.
    tops: usize,
    done_items: usize,
    /// The items that were pasted and where each one went: (from, to).
    pub pairs: Vec<(String, String)>,
    /// The destinations of `pairs` that had something there before, which was replaced or merged into.
    pub replaced: Vec<String>,
    /// How many items, and how many of `pairs`, were complete when the destination's volume was last synced.
    stored: (usize, usize),
    /// The drive the job writes to was taken away.
    gone: bool,
    /// The first symbolic link that was left out, and how many were: they are not copied, and not followed.
    left_out: Option<(String, u32)>,
}

fn join(dir: &str, name: &str) -> String {
    let sep = if dir.ends_with('/') { "" } else { "/" };
    format!("{}{}{}", dir, sep, name)
}

fn name_of(path: &str) -> &str {
    path.rsplit('/').next().unwrap_or(path)
}

fn parent_of(path: &str) -> &str {
    match path.rfind('/') {
        Some(0) => "/",
        Some(i) => &path[..i],
        None => "/",
    }
}

/// A name that is free in `dir`: "a (copy).txt", "a (copy 2).txt" ...
fn free_name(disk: &mut dyn Disk, dir: &str, name: &str) -> Result<String, String> {
    let (stem, ext) = match name.rfind('.') {
        Some(i) if i > 0 => name.split_at(i),
        _ => (name, ""),
    };
    for n in 1..1000 {
        let tail = if n == 1 { format!(" (copy){}", ext) } else { format!(" (copy {}){}", n, ext) };
        // the stem gives way, so that the name still fits
        let mut end = stem.len().min(NAME_BYTES.saturating_sub(tail.len()));
        while !stem.is_char_boundary(end) {
            end -= 1;
        }
        let candidate = format!("{}{}", &stem[..end], tail);
        let path = join(dir, &candidate);
        if disk.stat(&path).is_none() {
            return Ok(path);
        }
    }
    Err(format!("No free name for {}", name))
}

/// The path of an entry with its folder as it really is; the entry's own name stays, a link included.
fn real_entry(disk: &mut dyn Disk, path: &str) -> Option<String> {
    disk.real_folder(parent_of(path)).map(|folder| join(&folder, name_of(path)))
}

/// [`Disk::real_folder`], or the path as it is where that cannot be told.
fn folder_as_known(disk: &mut dyn Disk, dir: &str) -> String {
    disk.real_folder(dir).unwrap_or_else(|| String::from(dir))
}

impl Job {
    /// Copy (or with `cut` move) `sources` into the folder `into`. Everything is checked before anything is
    /// touched.
    pub fn new(disk: &mut dyn Disk, sources: &[String], into: &str, cut: bool) -> Result<Job, String> {
        let real_into = folder_as_known(disk, into);
        let mut job = Job { tops: sources.len(), done_items: 0, cut, drive: disk.drive(&real_into), folder: String::new(), unsettled: false, leaving: false, written: None, marker: None, tasks: Vec::new(), writing: None, buf: Vec::new(), status: Status::Working, for_all: None, bytes_total: 0, bytes_done: 0, placed: Vec::new(), pairs: Vec::new(), replaced: Vec::new(), left_out: None, stored: (0, 0), gone: false };
        job.folder = real_into.clone();
        let mut measure = Vec::new();
        for from in sources.iter().rev() {
            let name = name_of(from);
            let stat = disk.stat(from).ok_or_else(|| format!("{} is not there", name))?;
            // compared where the paths really lead: a link on the way gives one folder two names
            let real_from = real_entry(disk, from).unwrap_or_else(|| from.clone());
            if stat.is_dir && (real_into == real_from || real_into.starts_with(&format!("{}/", real_from))) {
                return Err(format!("{} cannot be put into itself", name));
            }
            if cut && folder_as_known(disk, parent_of(from)) == real_into {
                continue; // it is where it should be
            }
            if stat.is_dir {
                measure.push(Task::Measure(from.clone(), 0));
            } else {
                job.bytes_total += stat.size;
            }
            job.tasks.push(Task::Item { from: from.clone(), to: join(into, name), depth: 0, answer: None });
        }
        job.tasks.append(&mut measure); // measured first: they are at the end
        Ok(job)
    }

    /// Move each `from` to the path beside it, under that name: what undo and redo need between drives. A name
    /// that is taken is left alone, without a question. All destinations are on one drive.
    pub fn relocate(disk: &mut dyn Disk, pairs: &[(String, String)]) -> Result<Job, String> {
        let mut job = Job::new(disk, &[], pairs.first().map_or("/", |p| parent_of(&p.1)), true)?;
        job.for_all = Some(Answer::Skip);
        job.tops = pairs.len();
        let mut measure = Vec::new();
        for (from, to) in pairs.iter().rev() {
            let stat = disk.stat(from).ok_or_else(|| format!("{} is not there", name_of(from)))?;
            if stat.is_dir {
                measure.push(Task::Measure(from.clone(), 0));
            } else {
                job.bytes_total += stat.size;
            }
            job.tasks.push(Task::Item { from: from.clone(), to: to.clone(), depth: 0, answer: None });
        }
        job.tasks.append(&mut measure);
        Ok(job)
    }

    /// (items not done, items in all) of a job that has not ended well.
    pub fn left(&self) -> (usize, usize) {
        (self.tops - self.done_items.min(self.tops), self.tops)
    }

    /// [`left`](Job::left) for a job whose destination drive was taken away: what was written there but not
    /// synced since counts as not done.
    pub fn unstored(&self) -> (usize, usize) {
        if self.drive == 0 {
            return self.left();
        }
        (self.tops - self.stored.0.min(self.tops), self.tops)
    }

    /// The drive the job writes to is gone.
    pub fn drive_gone(&mut self) {
        self.gone = true;
    }

    /// The `pairs` that are known to be at their destination, which is all of them unless a job on another drive
    /// than the system's failed or lost its drive: then only those that were synced.
    pub fn standing(&self) -> &[(String, String)] {
        if self.drive != 0 && (self.gone || matches!(self.status, Status::Failed(_))) {
            &self.pairs[..self.stored.1.min(self.pairs.len())]
        } else {
            &self.pairs
        }
    }

    /// The destination's volume has just been synced: note what is complete.
    fn note_stored(&mut self) {
        let waiting = self.tasks.iter().filter(|t| matches!(t, Task::Item { depth: 0, .. })).count();
        let inside = self.writing.is_some() || self.tasks.iter().any(|t| matches!(t, Task::Leave(_) | Task::Item { depth: 1.., .. }));
        let under_way = usize::from(inside);
        self.stored = (self.tops.saturating_sub(waiting + under_way), self.pairs.len().saturating_sub(under_way));
    }

    pub fn status(&self) -> &Status {
        &self.status
    }

    /// Does the job move rather than copy?
    pub fn moves(&self) -> bool {
        self.cut
    }

    /// The name of the file or folder being worked on, if one is.
    pub fn current(&self) -> Option<&str> {
        let next = || match self.tasks.last() {
            Some(Task::Item { from, .. }) => Some(name_of(from)),
            _ => None,
        };
        self.writing.as_ref().map(|w| name_of(&w.from)).or_else(next)
    }

    /// Answer the clash in `status`.
    pub fn answer(&mut self, answer: Answer, for_all: bool) {
        if !matches!(self.status, Status::Asking(_)) {
            return;
        }
        if for_all {
            self.for_all = Some(answer);
        }
        if let Some(Task::Item { answer: a, .. }) = self.tasks.last_mut() {
            *a = Some(answer);
        }
        self.status = Status::Working;
    }

    /// Stop: the half-written file goes, everything finished stays.
    pub fn cancel(&mut self, disk: &mut dyn Disk) {
        if matches!(self.status, Status::Done | Status::Failed(_)) {
            return;
        }
        self.drop_temp(disk);
        self.tasks.clear();
        self.status = Status::Cancelled;
    }

    fn drop_temp(&mut self, disk: &mut dyn Disk) {
        if let Some(w) = self.writing.take() {
            let _ = disk.remove(&w.temp);
        }
    }

    /// Do one piece of work.
    pub fn step(&mut self, disk: &mut dyn Disk) -> &Status {
        if self.status == Status::Working {
            if let Err(message) = self.work(disk) {
                self.drop_temp(disk);
                self.drop_marker(disk);
                self.tasks.clear();
                self.status = Status::Failed(message);
            }
        }
        &self.status
    }

    fn work(&mut self, disk: &mut dyn Disk) -> Result<(), String> {
        if self.writing.is_some() {
            return self.write_piece(disk);
        }
        match self.tasks.pop() {
            // everything else is copied: once it is stored, say what was not
            None => {
                if !self.settled(disk)? {
                    return Ok(());
                }
                match self.left_out.take() {
                    None => self.status = Status::Done,
                    Some((name, 1)) => return Err(format!("{} is a symbolic link and was not copied", name)),
                    Some((name, n)) => return Err(format!("{} symbolic links were not copied, {} among them", n, name)),
                }
            }
            Some(Task::Measure(dir, depth)) => {
                if depth >= MAX_DEPTH {
                    return Err(format!("{} is nested too deep", name_of(&dir)));
                }
                for (name, stat) in disk.list(&dir)? {
                    if stat.is_dir {
                        self.tasks.push(Task::Measure(join(&dir, &name), depth + 1));
                    } else {
                        self.bytes_total += stat.size;
                    }
                }
            }
            Some(Task::Leave(dir)) => {
                // the source goes only when what stands for it is stored
                if !self.settled(disk)? {
                    self.tasks.push(Task::Leave(dir));
                } else if disk.list(&dir)?.is_empty() {
                    disk.remove(&dir)?;
                }
            }
            Some(Task::Item { from, to, depth, answer }) => self.item(disk, from, to, depth, answer)?,
        }
        Ok(())
    }

    /// Is all that was made stored? The system's own drive is left to its own times, unless originals on
    /// another drive are about to go: a drive can be pulled long before the system's volume is stored.
    fn settled(&mut self, disk: &mut dyn Disk) -> Result<bool, String> {
        if !self.unsettled || (self.drive == 0 && !self.leaving) {
            return Ok(true);
        }
        let file = match self.written.clone().or_else(|| self.marker.clone()) {
            Some(file) => file,
            None => {
                // only folders or renames: a file is needed to name the volume by
                let dir = self.folder.clone();
                let marker = (0..1000).map(|n| join(&dir, &part_name("stored", n))).find(|p| disk.stat(p).is_none());
                let marker = marker.ok_or_else(|| String::from("No free name on the drive"))?;
                disk.create_new(&marker)?;
                disk.close(&marker);
                self.marker = Some(marker.clone());
                marker
            }
        };
        let Some(answer) = disk.settle(&file) else { return Ok(false) };
        self.drop_marker(disk);
        answer.map_err(|e| format!("Cannot write to the drive: {}", e))?;
        self.unsettled = false;
        self.note_stored();
        Ok(true)
    }

    fn drop_marker(&mut self, disk: &mut dyn Disk) {
        if let Some(marker) = self.marker.take() {
            let _ = disk.remove(&marker);
        }
    }

    fn item(&mut self, disk: &mut dyn Disk, from: String, mut to: String, depth: u32, answer: Option<Answer>) -> Result<(), String> {
        let source = disk.stat(&from).ok_or_else(|| format!("{} is not there", name_of(&from)))?;
        let mut replace = false;
        if depth == 0 {
            // one item after the other: those that are not waiting behind this one are done
            let waiting = self.tasks.iter().filter(|t| matches!(t, Task::Item { depth: 0, .. })).count();
            self.done_items = self.tops.saturating_sub(waiting + 1);
        }
        // a copy into its own folder makes a second one: there is nothing to ask. Replacing would remove the
        // source itself, also when the two paths only differ by a link on the way
        let (real_from, real_to) = (real_entry(disk, &from), real_entry(disk, &to));
        let unknown = real_from.is_none() || real_to.is_none();
        let same = real_from.unwrap_or_else(|| from.clone()) == real_to.unwrap_or_else(|| to.clone());
        // only a rename takes a link along; a copy leaves it out, before anything is asked about it
        if source.is_link && !(self.cut && disk.drive(&from) == self.drive) {
            let count = self.left_out.as_ref().map_or(0, |l| l.1);
            let first = self.left_out.take().map_or_else(|| String::from(name_of(&from)), |l| l.0);
            self.left_out = Some((first, count + 1));
            self.bytes_done += source.size;
            return Ok(());
        }
        let answer = if same { Some(Answer::KeepBoth) } else { answer };
        if let Some(there) = disk.stat(&to) {
            // a link put over what it leads to would be left leading to itself, with the content gone
            let loops = source.is_link && disk.real_path(&from).is_some_and(|end| disk.real_path(&to) == Some(end));
            let can_replace = there.is_dir == source.is_dir && !same && !unknown && !loops;
            let answer = answer.or(self.for_all).filter(|a| *a != Answer::Replace || can_replace);
            match answer {
                None => {
                    let clash = Clash { from: from.clone(), to: to.clone(), is_dir: source.is_dir, can_replace };
                    self.tasks.push(Task::Item { from, to, depth, answer: None });
                    self.status = Status::Asking(clash);
                    return Ok(());
                }
                Some(Answer::Skip) => {
                    self.bytes_done += if source.is_dir { 0 } else { source.size };
                    return Ok(());
                }
                Some(Answer::KeepBoth) => to = free_name(disk, parent_of(&to), name_of(&to))?,
                Some(Answer::Replace) => replace = true,
            }
        }
        if depth == 0 {
            if replace {
                self.replaced.push(to.clone());
            }
            self.pairs.push((from.clone(), to.clone()));
            let name = String::from(name_of(&to));
            if !self.placed.contains(&name) {
                self.placed.push(name);
            }
        }
        // on one drive a move is a rename; a folder that is merged into goes item by item
        if self.cut && disk.drive(&from) == self.drive && !(replace && source.is_dir) {
            if replace {
                disk.replace(&from, &to)?;
            } else {
                disk.rename(&from, &to)?;
            }
            self.bytes_done += if source.is_dir { 0 } else { source.size };
            self.unsettled = true;
            return Ok(());
        }
        // an original on another drive will go: see `settled`
        self.leaving |= self.cut && disk.drive(&from) != self.drive;
        if source.is_dir {
            if depth >= MAX_DEPTH {
                return Err(format!("{} is nested too deep", name_of(&from)));
            }
            let entries = disk.list(&from)?;
            if !replace {
                disk.make_dir(&to)?;
                self.unsettled = true;
            }
            if self.cut {
                self.tasks.push(Task::Leave(from.clone()));
            }
            for (name, _) in entries.iter().rev() {
                self.tasks.push(Task::Item { from: join(&from, name), to: join(&to, name), depth: depth + 1, answer: None });
            }
            return Ok(());
        }
        let dir = parent_of(&to);
        let temp = (0..1000).map(|n| join(dir, &part_name(name_of(&to), n))).find(|p| disk.stat(p).is_none());
        let temp = temp.ok_or_else(|| format!("No free name for {}", name_of(&to)))?;
        disk.create_new(&temp)?;
        self.writing = Some(Writing { from, to, temp, offset: 0, replace });
        Ok(())
    }

    fn write_piece(&mut self, disk: &mut dyn Disk) -> Result<(), String> {
        let w = match self.writing.as_mut() {
            Some(w) => w,
            None => return Ok(()),
        };
        if self.buf.is_empty() {
            self.buf = alloc::vec![0u8; CHUNK];
        }
        let n = disk.read_at(&w.from, w.offset, &mut self.buf)?;
        if n > 0 {
            disk.append(&w.temp, &self.buf[..n])?;
            w.offset += n as u64;
            self.bytes_done += n as u64;
            return Ok(());
        }
        // Waiting for the disk is needed where a file that exists is at stake: one that is replaced, or a
        // source that is removed. A new copy is not: the file system never shows the new name with less than
        // was written before it (SenFS commits in order; littlefs commits a file when it is closed).
        if w.replace || self.cut {
            disk.sync(&w.temp)?;
        } else {
            disk.close(&w.temp);
        }
        // a failed close is not reported, so look before the name is given
        if disk.stat(&w.temp).map(|s| s.size) != Some(w.offset) {
            return Err(format!("Cannot write {}: not all of it was stored", name_of(&w.to)));
        }
        let taken = disk.stat(&w.to).is_some();
        if taken {
            if !w.replace {
                // the name was taken while the file was written: ask again, and write it again after
                let (from, to) = (w.from.clone(), w.to.clone());
                self.bytes_done = self.bytes_done.saturating_sub(w.offset);
                self.drop_temp(disk);
                // the name is another's now: the item is not there
                self.pairs.retain(|p| p.1 != to);
                self.tasks.push(Task::Item { from, to, depth: 0, answer: None });
                return Ok(());
            }
        }
        // giving the name is one step: should it fail, the source and what had the name are both as they were,
        // and the temporary file is removed with the job
        if taken {
            disk.replace(&w.temp, &w.to)?;
        } else {
            disk.rename(&w.temp, &w.to)?;
        }
        self.unsettled = true;
        let w = match self.writing.take() {
            Some(w) => w,
            None => return Ok(()),
        };
        if self.cut {
            // the new name has to be stored before the source goes: after a power cut or a pulled drive the file
            // is under one of the two names, never only the temporary one
            disk.sync(&w.to)?;
            disk.remove(&w.from)?;
            // the sync above stored all that was there
            self.unsettled = false;
            self.note_stored();
        }
        self.written = Some(w.to);
        Ok(())
    }
}

/// The jobs of a window: those that write to one drive run one after another, those for different drives side
/// by side.
#[derive(Default)]
pub struct Queue {
    pub jobs: Vec<Job>,
}

impl Queue {
    pub fn add(&mut self, job: Job) {
        self.jobs.push(job);
    }

    /// One piece of work for the first unfinished job of every drive.
    pub fn step(&mut self, disk: &mut dyn Disk) {
        let mut busy: Vec<u32> = Vec::new();
        for job in &mut self.jobs {
            if matches!(job.status, Status::Done | Status::Failed(_) | Status::Cancelled) || busy.contains(&job.drive) {
                continue;
            }
            busy.push(job.drive);
            job.step(disk);
        }
    }
}
