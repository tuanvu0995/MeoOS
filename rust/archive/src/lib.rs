//! Archives: listing, extracting and creating zip, tar and gzip files. See docs/apps/archives.md.
//!
//! The library opens no files itself: the caller supplies a `Source` (bytes in), a `Sink` (bytes out) or an
//! `Fs` (a file system). Work is done in steps of at most `CHUNK` bytes, so a window can draw progress and offer
//! Cancel between two steps without a thread. Memory use does not depend on the size of the archive.
//!
//! Archives are hostile input. The rules that keep an entry inside the destination are in `name` and `extract`.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

extern crate alloc;

mod compress;
mod crc;
mod deflate;
mod extract;
mod fs;
mod gzip;
mod io;
mod name;
mod reader;
mod tar;
mod time;
mod walk;
mod writer;
mod zip;
mod zlib;

pub use compress::{Compress, CompressOptions};
pub use extract::{Extract, ExtractOptions, Place};
pub use fs::{FileInfo, Fs};
pub use gzip::{GzipReader, GzipWriter};
pub use io::{Error, Result, Sink, Source, CHUNK};
pub use name::{archive_stem, join, numbered, safe_path, Unsafe, MAX_DEPTH, MAX_NAME, MAX_PATH};
pub use reader::Reader;
pub use walk::CompressSource;
pub use writer::{Format, Writer};
pub use zlib::ZlibReader;

use alloc::string::String;

/// What an entry is. Only files and directories are ever extracted.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind {
    File,
    Dir,
    /// A symbolic or hard link.
    Link,
    /// A device, a pipe or a kind this library does not know.
    Other,
}

/// One entry of an archive. `name` is exactly what the archive says: pass it through `safe_path` before use.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Entry {
    pub name: String,
    pub kind: Kind,
    /// Unpacked size in bytes; `None` for a plain .gz file, which does not say.
    pub size: Option<u64>,
    /// Seconds since 1970, UTC. `None` when the archive has no time.
    pub mtime: Option<i64>,
    pub executable: bool,
    pub encrypted: bool,
}

/// How far a job is. `total` counts are `None` when the format does not tell in advance.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Progress {
    pub bytes: u64,
    pub total_bytes: Option<u64>,
    pub entries: u64,
    pub total_entries: Option<u64>,
}

impl Progress {
    /// 0 to 100, or `None` when the total is unknown.
    pub fn percent(&self) -> Option<u8> {
        match self.total_bytes {
            Some(0) => Some(100),
            Some(t) => Some((self.bytes.min(t) as u128 * 100 / t as u128) as u8),
            None => None,
        }
    }
}

#[cfg(test)]
mod tests;
