//! Walks the files and folders to compress, one item at a time.

use crate::fs::{FileInfo, Fs};
use crate::io::{Error, Result};
use crate::name::{join, MAX_DEPTH, MAX_PATH};
use crate::Kind;
use alloc::string::String;
use alloc::vec::Vec;

pub(crate) struct Item {
    pub path: String,
    /// The name inside the archive.
    pub name: String,
    pub info: FileInfo,
}

/// What to compress: the path of a file or folder, and its name in the archive. An empty name stands for the
/// contents of a folder without the folder itself.
pub type CompressSource = (String, String);

/// Holds the listings of the folders on the way to the current item, not the whole tree.
pub(crate) struct Walk {
    /// The sources not yet visited, the next one last.
    top: Vec<CompressSource>,
    /// For each level: the folder's path, its name in the archive, and what is left in it.
    levels: Vec<(String, String, Vec<FileInfo>)>,
}

impl Walk {
    /// The sources, in this order, and everything below them.
    pub fn new(sources: &[CompressSource]) -> Self {
        Walk { top: sources.iter().rev().cloned().collect(), levels: Vec::new() }
    }

    pub fn next<F: Fs>(&mut self, fs: &mut F) -> Result<Option<Item>> {
        let item = loop {
            let Some((dir, prefix, left)) = self.levels.last_mut() else {
                let Some((path, name)) = self.top.pop() else { return Ok(None) };
                let info = fs.stat(&path)?.ok_or(Error::Changed)?;
                break Item { path, name, info };
            };
            match left.pop() {
                Some(info) => break Item { path: join(dir, &info.name), name: join(prefix, &info.name), info },
                None => drop(self.levels.pop()),
            }
        };
        if item.name.len() >= MAX_PATH || self.levels.len() >= MAX_DEPTH {
            return Err(Error::TooMany("nested folders"));
        }
        if item.info.kind == Kind::Dir {
            let mut inside = fs.read_dir(&item.path)?;
            inside.sort_by(|a, b| b.name.cmp(&a.name)); // popped from the end
            self.levels.push((item.path.clone(), item.name.clone(), inside));
        }
        Ok(Some(item))
    }
}
