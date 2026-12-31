//! The file system as the copy engine sees it (copyjob.rs). The file being read and the file being written
//! stay open from one piece to the next.

use crate::copyjob::{Disk, Stat};
use alloc::string::String;
use alloc::vec::Vec;
use alloc::sync::Arc;
use meokit::fs::{self, File, Mode, Seek};
use meokit::sync::Mutex;
use meokit::{sys, thread};

/// Which drive a path is on: 0 is the system volume, anything else one mounted volume. The mount points come
/// from the kernel. The folder is resolved first, so that a link on the way does not hide the volume.
fn drive_of(path: &str) -> u32 {
    let volumes = meokit::disks::volumes();
    if volumes.is_empty() {
        return 0;
    }
    let folder = fs::parent(path);
    let real = fs::canonicalize(&folder).map_or_else(|_| String::from(path), |f| fs::join(&f, fs::file_name(path)));
    volumes.iter().find(|v| v.holds(&real)).map_or(0, |v| (v.disk << 8 | v.part) + 1)
}

/// Why something in a folder could not be made, renamed or removed.
fn change(e: fs::Error, path: &str) -> String {
    if e.is_denied() {
        e.explain("change", &fs::parent(path))
    } else {
        e.message()
    }
}

#[derive(Default)]
pub struct RealDisk {
    reader: Option<(String, File)>,
    /// Where the reader stands: reading on needs no seek.
    read_to: u64,
    writer: Option<(String, File)>,
    /// The sync that is being waited for: its file, its answer and its thread.
    settling: Option<(String, Arc<Mutex<Option<Result<(), String>>>>, thread::JoinHandle)>,
}

/// How long one look at a sync that has not answered waits, so that a copy waiting for it does not spin.
const SETTLE_LOOK_MS: u32 = 5;

fn stored(path: &str) -> Result<(), String> {
    File::open(path, Mode::Read).and_then(|mut f| f.sync()).map_err(|e| e.message())
}

fn open_in(slot: &mut Option<(String, File)>, path: &str, mode: Mode) -> fs::Result<()> {
    if !matches!(slot, Some((p, _)) if p == path) {
        *slot = None;
        // opened again by name (a copy's temporary file): a link put there meanwhile is refused, not written
        let file = match mode {
            Mode::Read => File::open(path, mode)?,
            _ => File::open_no_follow(path, mode)?,
        };
        *slot = Some((String::from(path), file));
    }
    Ok(())
}

impl RealDisk {
    /// Close what is kept open for `path` before it is renamed or removed.
    fn forget(&mut self, path: &str) {
        for slot in [&mut self.reader, &mut self.writer] {
            if matches!(slot, Some((p, _)) if p == path) {
                *slot = None;
            }
        }
    }
}

impl Disk for RealDisk {
    fn stat(&mut self, path: &str) -> Option<Stat> {
        fs::metadata(path).ok().map(|m| Stat { is_dir: m.is_dir, is_link: m.is_link, size: m.size as u64 })
    }
    fn list(&mut self, dir: &str) -> Result<Vec<(String, Stat)>, String> {
        let entries = fs::read_dir(dir).map_err(|e| e.explain("read", dir))?;
        Ok(entries.into_iter().map(|e| (e.name, Stat { is_dir: e.is_dir, is_link: e.is_link, size: e.size as u64 })).collect())
    }
    fn real_folder(&mut self, dir: &str) -> Option<String> {
        fs::canonicalize(dir).ok()
    }
    fn real_path(&mut self, path: &str) -> Option<String> {
        fs::canonicalize(path).ok()
    }
    fn drive(&mut self, path: &str) -> u32 {
        drive_of(path)
    }
    fn make_dir(&mut self, path: &str) -> Result<(), String> {
        fs::create_dir(path).map_err(|e| change(e, path))
    }
    fn rename(&mut self, from: &str, to: &str) -> Result<(), String> {
        self.forget(from);
        // the kernel's rename replaces a file: look first. Another program could take the name between
        // the two calls; there is no rename that refuses to replace.
        if fs::exists(to) {
            return Err(alloc::format!("{} already exists", fs::file_name(to)));
        }
        fs::rename(from, to).map_err(|e| change(e, to))
    }
    fn replace(&mut self, from: &str, to: &str) -> Result<(), String> {
        self.forget(from);
        self.forget(to);
        // the kernel's rename puts the one in the place of the other in one step, also on littlefs
        fs::rename(from, to).map_err(|e| change(e, to))
    }
    fn remove(&mut self, path: &str) -> Result<(), String> {
        self.forget(path);
        fs::remove(path).map_err(|e| change(e, path))
    }
    fn read_at(&mut self, path: &str, offset: u64, buf: &mut [u8]) -> Result<usize, String> {
        if !matches!(&self.reader, Some((p, _)) if p == path) {
            self.read_to = 0;
        }
        open_in(&mut self.reader, path, Mode::Read).map_err(|e| e.explain("read", path))?;
        let file = match self.reader.as_mut() {
            Some((_, f)) => f,
            None => return Ok(0),
        };
        if offset != self.read_to {
            file.seek(Seek::Start(offset)).map_err(|e| e.message())?;
        }
        let n = file.read(buf).map_err(|e| e.message())?;
        self.read_to = offset + n as u64;
        Ok(n)
    }
    fn create_new(&mut self, path: &str) -> Result<(), String> {
        fs::create_new(path).map_err(|e| change(e, path))
    }
    fn append(&mut self, path: &str, data: &[u8]) -> Result<(), String> {
        open_in(&mut self.writer, path, Mode::Append).map_err(|e| e.message())?;
        match self.writer.as_mut() {
            Some((_, f)) => f.write_all(data).map_err(|e| e.message()),
            None => Ok(()),
        }
    }
    fn sync(&mut self, path: &str) -> Result<(), String> {
        open_in(&mut self.writer, path, Mode::Append).map_err(|e| e.message())?;
        let done = match self.writer.as_mut() {
            Some((_, f)) => f.sync().map_err(|e| e.message()),
            None => Ok(()),
        };
        self.writer = None;
        done
    }
    fn close(&mut self, path: &str) {
        self.forget(path);
    }
    /// The file system commits its whole volume for the fsync() of any file. That takes as long as the drive
    /// takes, so a thread waits for it and the window goes on.
    fn settle(&mut self, file: &str) -> Option<Result<(), String>> {
        if let Some((of, answer, _)) = &self.settling {
            if of == file {
                let Some(answer) = answer.lock().take() else {
                    sys::sleep_ms(SETTLE_LOOK_MS);
                    return None;
                };
                self.settling = None;
                return Some(answer);
            }
        }
        self.forget(file);
        let answer = Arc::new(Mutex::new(None));
        let (told, path) = (answer.clone(), String::from(file));
        match thread::spawn(move || {
            let done = stored(&path);
            *told.lock() = Some(done);
        }) {
            Ok(handle) => {
                self.settling = Some((String::from(file), answer, handle));
                None
            }
            Err(_) => Some(stored(file)),
        }
    }
}
