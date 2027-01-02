//! What rust/archive needs from the system: its `Fs`, `Source` and `Sink` over the file calls. Shared by the
//! archive commands (apps/arctool) and, later, the Archiver app. See docs/system/archive-commands.md.

use crate::arcpath;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use archive::{Error, FileInfo, Fs, Kind, Result, Sink, Source, Unsafe};
use core::ffi::{c_char, c_int, c_void};
use meokit::pathparts::split_entry;
use meokit::fs;

extern "C" {
    // user/include/c3os.h
    fn vfs_open(path: *const c_char, flags: c_int) -> c_int;
    fn vfs_read(fd: c_int, buf: *mut c_void, n: u32) -> c_int;
    fn vfs_write(fd: c_int, buf: *const c_void, n: u32) -> c_int;
    fn vfs_close(fd: c_int) -> c_int;
    fn vfs_chmod(path: *const c_char, mode: u16) -> c_int;
    fn vfs_fchmod(fd: c_int, mode: u16) -> c_int;
    fn vfs_folder_open(path: *const c_char) -> c_int;
    fn vfs_open_at(dir: c_int, name: *const c_char, flags: c_int) -> c_int;
    fn vfs_mkdir_at(dir: c_int, name: *const c_char) -> c_int;
    fn vfs_rename_at(dir: c_int, name: *const c_char, to_dir: c_int, to_name: *const c_char) -> c_int;
    fn vfs_getcwd(buf: *mut u8, max: c_int) -> c_int;
    fn lseek(fd: c_int, off: i64, whence: c_int) -> i64;
    fn getpid() -> c_int;
}

const VO_READ: c_int = 1;
const VO_WRITE: c_int = 2;
const VO_CREAT: c_int = 4;
const VO_TRUNC: c_int = 8;
const VO_EXCL: c_int = 32;
const ENOENT: i32 = -2;
const EACCES: i32 = -13;

/// The longest file name the file system takes (VNAME_MAX less the terminating zero).
pub const MAX_NAME: usize = fs::NAME_MAX - 1;

fn cstr(s: &str) -> Vec<u8> {
    let mut v = Vec::from(s.as_bytes());
    v.push(0);
    v
}

fn check(r: c_int) -> Result<c_int> {
    if r < 0 {
        Err(Error::Io(r))
    } else {
        Ok(r)
    }
}

/// An open descriptor. The standard streams are not closed.
pub struct Fd(c_int);

impl Fd {
    pub fn stdin() -> Fd {
        Fd(0)
    }

    /// A descriptor that another call opened; closed when this is dropped.
    pub fn from_raw(fd: c_int) -> Fd {
        Fd(fd)
    }

    pub fn raw(&self) -> c_int {
        self.0
    }

    pub fn stdout() -> Fd {
        Fd(1)
    }

    pub fn stderr() -> Fd {
        Fd(2)
    }

    fn open(path: &str, flags: c_int) -> Result<Fd> {
        check(unsafe { vfs_open(cstr(path).as_ptr() as *const c_char, flags) }).map(Fd)
    }

    pub fn open_read(path: &str) -> Result<Fd> {
        Fd::open(path, VO_READ)
    }

    /// A new file at `path`; an error when the name is taken, by a symbolic link too, so that nothing is
    /// written through one.
    pub fn create(path: &str) -> Result<Fd> {
        Fd::open(path, VO_WRITE | VO_CREAT | VO_EXCL)
    }

    /// Creates `path` or empties it: for an output the user named. A link there is followed, as by a
    /// redirection.
    pub fn create_or_empty(path: &str) -> Result<Fd> {
        Fd::open(path, VO_WRITE | VO_CREAT | VO_TRUNC)
    }

    pub fn read(&mut self, buf: &mut [u8]) -> Result<usize> {
        let n = buf.len().min(0x4000_0000) as u32;
        check(unsafe { vfs_read(self.0, buf.as_mut_ptr() as *mut c_void, n) }).map(|n| n as usize)
    }

    pub fn write_all(&mut self, mut data: &[u8]) -> Result<()> {
        while !data.is_empty() {
            let n = data.len().min(0x4000_0000) as u32;
            let done = check(unsafe { vfs_write(self.0, data.as_ptr() as *const c_void, n) })?;
            if done == 0 {
                return Err(Error::NoSpace);
            }
            data = &data[done as usize..];
        }
        Ok(())
    }

    fn seek(&mut self, to: i64, whence: c_int) -> Result<()> {
        let r = unsafe { lseek(self.0, to, whence) };
        if r < 0 {
            Err(Error::Io(r as i32))
        } else {
            Ok(())
        }
    }

    /// Overwrites bytes written earlier; writing goes on at the end.
    fn patch(&mut self, pos: u64, data: &[u8]) -> Result<()> {
        self.seek(pos as i64, 0)?;
        self.write_all(data)?;
        self.seek(0, 2)
    }
}

impl Drop for Fd {
    fn drop(&mut self) {
        if self.0 > 2 {
            unsafe { vfs_close(self.0) };
        }
    }
}

impl Sink for Fd {
    fn write_all(&mut self, data: &[u8]) -> Result<()> {
        Fd::write_all(self, data)
    }
    /// Fails for a pipe or a terminal, which cannot seek.
    fn patch(&mut self, pos: u64, data: &[u8]) -> Result<()> {
        Fd::patch(self, pos, data)
    }
}

/// Archive bytes from a file, or from the standard input.
pub struct Input {
    fd: Fd,
    pos: u64,
    size: Option<u64>,
}

impl Input {
    pub fn stdin() -> Input {
        Input { fd: Fd::stdin(), pos: 0, size: None }
    }

    pub fn file(path: &str) -> Result<Input> {
        let info = stat(path)?.ok_or(Error::Io(ENOENT))?;
        if info.kind == Kind::Dir {
            return Err(Error::Io(-21));
        }
        // a device has no size: it is read as a stream. A symbolic link has that of the file it leads to.
        let size = match info.kind {
            Kind::File => Some(info.size),
            Kind::Link => fs::followed_metadata(path).ok().filter(|m| !m.is_dir && !m.is_device).map(|m| m.size),
            _ => None,
        };
        Ok(Input { fd: Fd::open_read(path)?, pos: 0, size })
    }
}

impl Source for Input {
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize> {
        if pos != self.pos {
            self.fd.seek(pos as i64, 0)?;
            self.pos = pos;
        }
        let n = self.fd.read(buf)?;
        self.pos += n as u64;
        Ok(n)
    }
    fn size(&self) -> Option<u64> {
        self.size
    }
}

/// What is at `path`, or `None` when there is nothing.
pub fn stat(path: &str) -> Result<Option<FileInfo>> {
    let meta = match fs::metadata(path) {
        Err(e) if e == fs::Error::NOT_FOUND => return Ok(None),
        r => io(r)?,
    };
    let kind = if meta.is_link {
        Kind::Link
    } else if meta.is_dir {
        Kind::Dir
    } else if meta.is_device {
        Kind::Other
    } else {
        Kind::File
    };
    let name = String::from(arcpath::name_of(path));
    // modification times are not stored in archives yet
    Ok(Some(FileInfo { name, kind, size: meta.size, executable: meta.mode & 0o111 != 0, mtime: None }))
}

pub fn set_executable(path: &str) -> Result<()> {
    check(unsafe { vfs_chmod(cstr(path).as_ptr() as *const c_char, 0o755) }).map(|_| ())
}

/// The id of this process, the tag of its hidden files.
pub fn process_id() -> u32 {
    unsafe { getpid() as u32 }
}

/// The working folder.
pub fn current_dir() -> String {
    let mut buf = alloc::vec![0u8; fs::PATH_MAX];
    if unsafe { vfs_getcwd(buf.as_mut_ptr(), buf.len() as c_int) } < 0 {
        return String::from("/");
    }
    let n = buf.iter().position(|&b| b == 0).unwrap_or(0);
    String::from_utf8_lossy(&buf[..n]).into_owned()
}

/// The most data to write: the free space less a reserve, so that the file system is not filled to the last block.
pub fn room() -> u64 {
    let free = fs::disk_usage().map_or(u64::MAX, |(total, used)| total.saturating_sub(used));
    free.saturating_sub((free / 50).max(256 * 1024))
}

/// The file system of an archive job. Paths are absolute and normalized.
pub struct Disk {
    /// Refuse to create or replace anything in a system folder. Set for extraction.
    guard: bool,
    /// The job's tag: a hidden file or folder that carries it is left over from an earlier process.
    tag: u32,
    /// The path of the call that failed last, for the message.
    pub failed: Option<String>,
    /// Set when the guard refused a path.
    pub refused: bool,
}

impl Disk {
    pub fn new(guard: bool, tag: u32) -> Disk {
        Disk { guard, tag, failed: None, refused: false }
    }

    fn note<T>(&mut self, path: &str, result: Result<T>) -> Result<T> {
        if matches!(result, Err(Error::Io(_) | Error::NoSpace)) {
            self.failed = Some(String::from(path));
        }
        result
    }

    fn allow(&mut self, path: &str) -> Result<()> {
        if self.guard && arcpath::is_protected(path) {
            self.refused = true;
            return self.note(path, Err(Error::Io(EACCES)));
        }
        Ok(())
    }

    fn leftover(&self, path: &str) -> bool {
        let name = arcpath::name_of(path);
        name == format!(".extract-{}", self.tag) || name == format!(".compress-{}", self.tag)
    }

    /// Makes room for a new file or folder, which must not exist.
    fn vacate(&mut self, path: &str) -> Result<()> {
        self.allow(path)?;
        if self.leftover(path) {
            self.remove_all(path)?;
        }
        match stat(path) {
            Ok(None) => Ok(()),
            Ok(Some(_)) => Err(Error::Exists),
            Err(e) => self.note(path, Err(e)),
        }
    }
}

/// The folder of `path`, held open and reached without any symbolic link, and the name in it. What is made
/// through it lands there, also when a folder on the way is swapped for a link while an archive is unpacked.
fn held(path: &str) -> Result<(Fd, Vec<u8>)> {
    let folder = check(unsafe { vfs_folder_open(cstr(arcpath::folder_of(path)).as_ptr() as *const c_char) })?;
    Ok((Fd(folder), cstr(arcpath::name_of(path))))
}

/// `dir` with its symbolic links resolved: where the user's choice really leads, also when its last folder is
/// still to be made. Itself when it cannot be told.
pub fn real_folder(dir: &str) -> String {
    if let Ok(real) = fs::canonicalize(dir) {
        return real;
    }
    let made_in = split_entry(dir).and_then(|(folder, name)| Some(fs::join(&fs::canonicalize(folder).ok()?, name)));
    made_in.unwrap_or_else(|| String::from(dir))
}

fn io<T>(result: fs::Result<T>) -> Result<T> {
    result.map_err(|e| Error::Io(e.0))
}

impl Fs for Disk {
    type File = Fd;
    fn stat(&mut self, path: &str) -> Result<Option<FileInfo>> {
        let r = stat(path);
        self.note(path, r)
    }
    fn read_dir(&mut self, path: &str) -> Result<Vec<FileInfo>> {
        let list = io(fs::read_dir(path)).map(|entries| {
            entries
                .into_iter()
                .map(|e| FileInfo {
                    kind: if e.is_link { Kind::Link } else if e.is_dir { Kind::Dir } else { Kind::File },
                    size: e.size as u64,
                    executable: e.mode & 0o111 != 0,
                    mtime: None,
                    name: e.name,
                })
                .collect()
        });
        self.note(path, list)
    }
    fn open(&mut self, path: &str) -> Result<Fd> {
        let r = Fd::open_read(path);
        self.note(path, r)
    }
    fn read(&mut self, file: &mut Fd, buf: &mut [u8]) -> Result<usize> {
        file.read(buf)
    }
    fn create(&mut self, path: &str, executable: bool) -> Result<Fd> {
        self.vacate(path)?;
        let file = held(path).and_then(|(dir, name)| {
            let name = name.as_ptr() as *const c_char;
            check(unsafe { vfs_open_at(dir.raw(), name, VO_WRITE | VO_CREAT | VO_EXCL) }).map(Fd)
        });
        let file = self.note(path, file)?;
        if executable {
            let r = check(unsafe { vfs_fchmod(file.raw(), 0o755) }).map(|_| ());
            self.note(path, r)?;
        }
        Ok(file)
    }
    fn write_all(&mut self, file: &mut Fd, data: &[u8]) -> Result<()> {
        file.write_all(data)
    }
    fn patch(&mut self, file: &mut Fd, pos: u64, data: &[u8]) -> Result<()> {
        file.patch(pos, data)
    }
    fn create_dir(&mut self, path: &str) -> Result<()> {
        self.vacate(path)?;
        let r = held(path).and_then(|(dir, name)| {
            check(unsafe { vfs_mkdir_at(dir.raw(), name.as_ptr() as *const c_char) }).map(|_| ())
        });
        self.note(path, r)
    }
    fn rename(&mut self, from: &str, to: &str) -> Result<()> {
        self.allow(to)?;
        let r = held(from).and_then(|(a, name)| {
            let (b, to_name) = held(to)?;
            let (name, to_name) = (name.as_ptr() as *const c_char, to_name.as_ptr() as *const c_char);
            check(unsafe { vfs_rename_at(a.raw(), name, b.raw(), to_name) }).map(|_| ())
        });
        self.note(to, r)
    }
    fn remove_all(&mut self, path: &str) -> Result<()> {
        self.allow(path)?;
        match fs::remove_all(path) {
            Err(e) if e != fs::Error::NOT_FOUND => self.note(path, Err(Error::Io(e.0))),
            _ => Ok(()),
        }
    }
}

/// An error as the reason of a message.
pub fn reason(error: &Error) -> String {
    match error {
        Error::Io(code) => fs::Error(*code).message(),
        Error::Exists => "File exists".to_string(),
        Error::NotArchive => "not an archive, or not in this format".to_string(),
        Error::Damaged(what) => format!("damaged: {what}"),
        Error::Unsupported(what) => format!("not supported: {what}"),
        Error::Encrypted => "encrypted with a password".to_string(),
        Error::NoSpace => "No space left on device".to_string(),
        Error::Changed => "a file changed while it was read".to_string(),
        Error::TooMany(what) => format!("too many {what}"),
    }
}

/// Why an entry was not extracted.
pub fn skip_reason(why: Unsafe) -> &'static str {
    match why {
        Unsafe::Outside => "the path leaves the destination",
        Unsafe::Character => "the name has unsafe characters",
        Unsafe::TooLong => "the name is too long",
        Unsafe::Special => "links and special files are not extracted",
        Unsafe::Duplicate => "exists already",
    }
}
