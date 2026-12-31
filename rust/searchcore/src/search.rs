//! The best results over the fixed entries (apps, settings pages) and the file index.

use crate::index::Index;
use crate::matching::Query;
use alloc::string::String;
use alloc::vec::Vec;

/// A fixed entry: an app or a settings page.
pub struct Entry {
    pub name: String,
    /// Further words that find it, separated by spaces ("wallpaper background"). Ranked below the name.
    pub words: String,
    /// True for a settings page, false for an app. Apps are listed first.
    pub setting: bool,
}

/// What a result stands for.
#[derive(Debug, PartialEq, Clone)]
pub enum Target {
    /// `entries[i]`.
    Entry(usize),
    /// A file or folder, by full path.
    File { path: String, folder: bool },
}

#[derive(Debug, PartialEq, Clone)]
/// One result row.
pub struct Hit {
    /// The name to show.
    pub name: String,
    /// What to open.
    pub target: Target,
}

/// Rank added to a match on `Entry::words`, so that it never beats a match on a name.
const BY_WORDS: u8 = 4;

/// Sort key, lower first: group (app, setting, file), rank, folder levels, name length.
type Key = (u8, u8, u8, u16);

/// The `limit` best results, apps first, then settings pages, then files. The file part keeps at least
/// `limit / 2` rows when enough files match, so that many matching apps cannot hide every file.
pub fn search(query: &Query, entries: &[Entry], files: &Index, limit: usize) -> Vec<Hit> {
    let mut buffer = String::new();
    if query.is_empty() {
        return Vec::new();
    }

    let mut fixed: Vec<(Key, usize)> = Vec::new();
    for (i, e) in entries.iter().enumerate() {
        let rank = query
            .rank(&e.name, &mut buffer)
            .or_else(|| query.rank(&e.words, &mut buffer).map(|r| r + BY_WORDS));
        if let Some(rank) = rank {
            keep_best(&mut fixed, ((e.setting as u8, rank, 0, e.name.len() as u16), i), limit);
        }
    }

    let mut found: Vec<(Key, usize)> = Vec::new();
    for i in 0..files.len() {
        if let Some(rank) = query.rank(files.name(i), &mut buffer) {
            keep_best(
                &mut found,
                ((2, rank, files.depth(i), files.name(i).len() as u16), i),
                limit,
            );
        }
    }

    let fixed_rows = fixed.len().min(limit - found.len().min(limit / 2));
    let mut hits = Vec::with_capacity(limit);
    for &(_, i) in &fixed[..fixed_rows] {
        hits.push(Hit {
            name: entries[i].name.clone(),
            target: Target::Entry(i),
        });
    }
    for &(_, i) in found.iter().take(limit - fixed_rows) {
        let mut path = String::new();
        files.path_into(i, &mut path);
        let folder = files.is_folder(i);
        hits.push(Hit {
            name: String::from(files.name(i)),
            target: Target::File { path, folder },
        });
    }
    hits
}

/// Inserts into a list sorted by (key, index) that never holds more than `limit` items.
fn keep_best(list: &mut Vec<(Key, usize)>, item: (Key, usize), limit: usize) {
    let at = list.partition_point(|x| *x < item);
    if at < limit {
        list.truncate(limit - 1);
        list.insert(at, item);
    }
}
