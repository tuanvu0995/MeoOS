//! The file system as the note store sees it: the `Storage` trait, its implementation over the kernel's VFS
//! and the store's error type. The tests implement `Storage` in memory (tests.rs).

use alloc::string::String;
use alloc::vec::Vec;

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Error {
    NotFound,
    /// The name is taken (a folder of that name, or no free ` N` suffix left).
    Exists,
    /// Not a note path of this store, or a name that is empty, hidden or contains `/`.
    InvalidName,
    /// The operation is not allowed on `Sticky` or `.trash`.
    Reserved,
    /// A name would pass `NAME_MAX` or a path `PATH_MAX`. Nothing is truncated to fit.
    PathTooLong,
    /// The note or the new content is larger than `EDIT_MAX`.
    TooLarge,
    /// A folder still holds something that is not a note.
    NotEmpty,
    /// Any other file system error: the negative errno value from the VFS.
    Io(i32),
}

impl Error {
    /// Map a negative errno value of the VFS (`VE_*` in include/vfs.h).
    pub fn from_errno(e: i32) -> Self {
        match e {
            -2 => Error::NotFound,
            -17 => Error::Exists,
            -36 => Error::PathTooLong,
            -39 => Error::NotEmpty,
            _ => Error::Io(e),
        }
    }
}

pub type Result<T> = core::result::Result<T, Error>;

#[derive(Clone, Debug, PartialEq)]
pub struct DirEntry {
    pub name: String,
    pub size: u32,
    pub is_dir: bool,
}

/// What the store needs from a file system. `KernelFs` is the real one; the tests use one in memory.
pub trait Storage {
    /// The first `max` bytes of a file (the whole file when it is shorter).
    fn read(&self, path: &str, max: usize) -> Result<Vec<u8>>;
    /// Create or replace a file.
    fn write(&self, path: &str, data: &[u8]) -> Result<()>;
    /// Rename a file or directory. An existing file at `to` is replaced in one step.
    fn rename(&self, from: &str, to: &str) -> Result<()>;
    /// Remove a file or an empty directory.
    fn remove(&self, path: &str) -> Result<()>;
    fn read_dir(&self, path: &str) -> Result<Vec<DirEntry>>;
    fn create_dir(&self, path: &str) -> Result<()>;
    /// (size, is_dir), or `None` when nothing is there.
    fn stat(&self, path: &str) -> Option<(u32, bool)>;
}

/// `Storage` over the kernel's VFS.
#[cfg(not(test))]
pub struct KernelFs;

#[cfg(not(test))]
impl Storage for KernelFs {
    fn read(&self, path: &str, max: usize) -> Result<Vec<u8>> {
        meokit::fs::read_max(path, max).map_err(|e| Error::from_errno(e.0))
    }
    fn write(&self, path: &str, data: &[u8]) -> Result<()> {
        // the names written here are fixed (temporary and state files): a link put at one is refused
        meokit::fs::File::open_no_follow(path, meokit::fs::Mode::Write)
            .and_then(|mut f| f.write_all(data))
            .map_err(|e| Error::from_errno(e.0))
    }
    fn rename(&self, from: &str, to: &str) -> Result<()> {
        meokit::fs::rename(from, to).map_err(|e| Error::from_errno(e.0))
    }
    fn remove(&self, path: &str) -> Result<()> {
        meokit::fs::remove(path).map_err(|e| Error::from_errno(e.0))
    }
    fn read_dir(&self, path: &str) -> Result<Vec<DirEntry>> {
        let list = meokit::fs::read_dir(path).map_err(|e| Error::from_errno(e.0))?;
        Ok(list.into_iter().map(|e| DirEntry { name: e.name, size: u32::try_from(e.size).unwrap_or(u32::MAX), is_dir: e.is_dir }).collect())
    }
    fn create_dir(&self, path: &str) -> Result<()> {
        meokit::fs::create_dir(path).map_err(|e| Error::from_errno(e.0))
    }
    fn stat(&self, path: &str) -> Option<(u32, bool)> {
        // a note is far below 4 GB; a larger file only has to look too large
        meokit::fs::stat(path).ok().map(|(size, dir)| (u32::try_from(size).unwrap_or(u32::MAX), dir))
    }
}
