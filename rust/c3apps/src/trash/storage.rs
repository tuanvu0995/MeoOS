//! The file system as the trash sees it: the `Storage` trait, its implementation over the kernel and the
//! trash's error type. The tests implement `Storage` in memory (tests.rs).

use alloc::string::String;
use alloc::vec::Vec;

/// Negative errno values (`VE_*` in include/vfs.h, `C3_E*` in include/c3os_syscall.h) the trash tells apart.
pub mod errno {
    pub const PERM: i32 = -1;
    pub const NOENT: i32 = -2;
    #[cfg(test)]
    pub const IO: i32 = -5;
    pub const ACCES: i32 = -13;
    pub const EXIST: i32 = -17;
    /// Not returned by the VFS yet (there is one disk); here for the day a second volume is mounted.
    pub const XDEV: i32 = -18;
    pub const NOTDIR: i32 = -20;
    pub const INVAL: i32 = -22;
    pub const NOSPC: i32 = -28;
    pub const ROFS: i32 = -30;
    pub const NAMETOOLONG: i32 = -36;
    #[cfg(test)]
    pub const NOTEMPTY: i32 = -39;
}

/// Why a trash operation failed.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum TrashError {
    /// The item is not there (to trash: the path; to restore or delete: the item in the trash).
    NotFound,
    /// Not allowed: no permission on the item's folder, a sandboxed app without access to it, or an item
    /// that is never trashed (`/`, a mount point, the home directory or a folder above it, a trash folder
    /// or anything in one).
    Denied,
    /// The volume is read-only, or its trash folder cannot be created or written. Nothing was changed.
    NoTrashOnVolume,
    /// The volume is full. Nothing was changed.
    NoSpace,
    /// The move would cross to another volume. The trash never copies.
    CrossVolume,
    /// Not an absolute, normalized path (no `.`, `..` or empty components, no trailing `/`).
    InvalidPath,
    /// A name or path would pass the limits of the VFS.
    PathTooLong,
    /// No free name is left (999 items of the same name).
    Exists,
    /// Any other error: the negative errno value from the kernel.
    Io(i32),
}

impl TrashError {
    /// The error for a negative errno value from the kernel.
    pub fn from_errno(e: i32) -> Self {
        match e {
            errno::NOENT => TrashError::NotFound,
            errno::PERM | errno::ACCES => TrashError::Denied,
            errno::ROFS => TrashError::NoTrashOnVolume,
            errno::NOSPC => TrashError::NoSpace,
            errno::XDEV => TrashError::CrossVolume,
            errno::INVAL => TrashError::InvalidPath,
            errno::NAMETOOLONG => TrashError::PathTooLong,
            errno::EXIST => TrashError::Exists,
            _ => TrashError::Io(e),
        }
    }

    /// True when trashing failed because of the volume, not the item: the caller may offer to delete the
    /// item for good instead.
    pub fn can_delete_instead(&self) -> bool {
        matches!(self, TrashError::NoTrashOnVolume | TrashError::NoSpace)
    }
}

pub type Result<T> = core::result::Result<T, TrashError>;
/// Result of a `Storage` call: the error is the negative errno value.
pub type Io<T> = core::result::Result<T, i32>;

#[derive(Clone, Debug, PartialEq)]
pub struct DirEntry {
    pub name: String,
    /// Bytes; 0 for a directory.
    pub size: u64,
    /// False for a symbolic link, also one that points to a directory: links are never followed.
    pub is_dir: bool,
}

/// What the trash needs from the system. `KernelFs` is the real one; the tests use one in memory.
pub trait Storage {
    /// Mount points of the volumes that hold files, `/` included. A path belongs to the longest one that
    /// is a prefix of it.
    fn volumes(&self) -> Vec<String>;
    /// Move one item to the trash of its volume: the system call (docs/system/trash.md gives its steps). This is
    /// the only way in; the calls below never put anything into a trash folder.
    fn trash(&self, path: &str) -> Io<()>;
    /// The first `max` bytes of a file.
    fn read(&self, path: &str, max: usize) -> Io<Vec<u8>>;
    fn create_dir(&self, path: &str) -> Io<()>;
    /// Rename a file or directory in one step, never by copying (`XDEV` across volumes). It may replace an
    /// existing file at `to` (the VFS does), so callers check first.
    fn rename(&self, from: &str, to: &str) -> Io<()>;
    /// Remove a file, a symbolic link or an empty directory.
    fn remove(&self, path: &str) -> Io<()>;
    /// Remove the folder `path` with everything in it, holding each folder open on the way, so that a folder
    /// swapped for a link cannot lead the removal elsewhere. `None`: the caller walks by path (no links here).
    fn remove_held(&self, _path: &str) -> Option<Io<()>> {
        None
    }
    /// The entries of a directory, without `.` and `..`.
    fn read_dir(&self, path: &str) -> Io<Vec<DirEntry>>;
    /// (size, is_dir) of what has this name, not following a symbolic link; `None` when nothing is there.
    fn stat(&self, path: &str) -> Option<(u64, bool)>;
}

/// `Storage` over the kernel, with the bindings of fs.rs.
#[cfg(not(test))]
pub struct KernelFs;

#[cfg(not(test))]
impl Storage for KernelFs {
    fn volumes(&self) -> Vec<String> {
        // The system volume and the mounted volumes of other disks. /proc, /dev and /bin hold nothing that
        // can be moved.
        let mut all = alloc::vec![String::from("/")];
        all.extend(meokit::disks::volumes().into_iter().map(|v| v.at));
        all
    }
    fn trash(&self, path: &str) -> Io<()> {
        meokit::fs::trash(path).map_err(|e| e.0)
    }
    fn read(&self, path: &str, max: usize) -> Io<Vec<u8>> {
        let mut data = meokit::fs::read(path).map_err(|e| e.0)?;
        data.truncate(max);
        Ok(data)
    }
    fn create_dir(&self, path: &str) -> Io<()> {
        meokit::fs::create_dir(path).map_err(|e| e.0)
    }
    fn rename(&self, from: &str, to: &str) -> Io<()> {
        meokit::fs::rename(from, to).map_err(|e| e.0)
    }
    fn remove(&self, path: &str) -> Io<()> {
        meokit::fs::remove(path).map_err(|e| e.0)
    }
    fn remove_held(&self, path: &str) -> Option<Io<()>> {
        Some(meokit::fs::remove_all(path).map_err(|e| e.0))
    }
    fn read_dir(&self, path: &str) -> Io<Vec<DirEntry>> {
        let list = meokit::fs::read_dir(path).map_err(|e| e.0)?;
        Ok(list
            .into_iter()
            .map(|e| DirEntry {
                name: e.name,
                size: e.size as u64,
                is_dir: e.is_dir,
            })
            .collect())
    }
    fn stat(&self, path: &str) -> Option<(u64, bool)> {
        meokit::fs::stat(path).ok().map(|(size, is_dir)| (size as u64, is_dir))
    }
}
