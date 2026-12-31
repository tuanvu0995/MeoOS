//! The file system operations a job needs. MeoOS programs implement this over their file calls, tests over memory.

use crate::io::{Error, Result};
use crate::name::{join, numbered};
use crate::Kind;
use alloc::string::String;
use alloc::vec::Vec;

#[derive(Clone, Debug)]
pub struct FileInfo {
    pub name: String,
    pub kind: Kind,
    pub size: u64,
    pub executable: bool,
    /// Seconds since 1970, or `None` where the file system keeps no time.
    pub mtime: Option<i64>,
}

/// Paths are the caller's absolute paths, with names that passed `safe_path` appended.
/// No call may follow a symbolic link in the last part of a path. An open file is closed when the `File` is dropped.
pub trait Fs {
    type File;
    /// What is at `path`, or `None` when there is nothing.
    fn stat(&mut self, path: &str) -> Result<Option<FileInfo>>;
    fn read_dir(&mut self, path: &str) -> Result<Vec<FileInfo>>;
    fn open(&mut self, path: &str) -> Result<Self::File>;
    /// Reads at the current position; 0 at the end.
    fn read(&mut self, file: &mut Self::File, buf: &mut [u8]) -> Result<usize>;
    /// Creates a file for the current user with mode 0644, or 0755 when `executable`. Must fail with
    /// `Error::Exists` when there is anything at `path`.
    fn create(&mut self, path: &str, executable: bool) -> Result<Self::File>;
    fn write_all(&mut self, file: &mut Self::File, data: &[u8]) -> Result<()>;
    /// Overwrites bytes written earlier; later `write_all` calls still append.
    fn patch(&mut self, file: &mut Self::File, pos: u64, data: &[u8]) -> Result<()>;
    /// Creates a directory (0755). Must fail with `Error::Exists` when there is anything at `path`.
    fn create_dir(&mut self, path: &str) -> Result<()>;
    /// Renames; a file at `to` is replaced.
    fn rename(&mut self, from: &str, to: &str) -> Result<()>;
    /// Removes a file or a whole directory. Nothing at `path` is not an error.
    fn remove_all(&mut self, path: &str) -> Result<()>;
}

/// The path for `name` in `dir`, with a number when the name is taken.
pub(crate) fn free_path<F: Fs>(fs: &mut F, dir: &str, name: &str, is_dir: bool, max_name: usize) -> Result<String> {
    let mut path = join(dir, name);
    for n in 2..10_000 {
        if fs.stat(&path)?.is_none() {
            return Ok(path);
        }
        path = join(dir, &numbered(name, n, is_dir, max_name));
    }
    Err(Error::Exists)
}
