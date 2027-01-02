//! From a request's names to the files of a share, and the changes a request may make to them. The process is
//! confined to the shared folders (docs/network/sharing.md): these checks give a clean answer, the kernel holds the line.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

use meokit::fs::{self, Error};
use meokit::share::Share;

use super::pages::Item;

/// The system's longest path, without the 0.
const PATH_MAX: usize = 127;
/// A folder with more entries is shown cut.
pub const ENTRIES_MAX: usize = 2000;

pub struct Target {
    /// The number of the share.
    pub share: usize,
    pub path: String,
    /// The address, "/Name/sub/file", not encoded.
    pub url: String,
    /// The share's folder itself.
    pub root: bool,
    /// One of the files macOS writes beside every other: taken and forgotten, as hidden names are not shared.
    pub apple: bool,
}

/// `names` of a request target. `Err`: the status to answer with.
pub fn resolve(shares: &[(Share, String)], names: &[String]) -> Result<Target, u16> {
    let name = names.first().ok_or(404u16)?;
    let share = shares.iter().position(|(s, _)| &s.name == name).ok_or(404u16)?;
    let mut path = shares[share].0.path.clone();
    let mut apple = false;
    for (i, part) in names.iter().enumerate().skip(1) {
        if part.starts_with('.') {
            apple = i == names.len() - 1 && (part.starts_with("._") || part == ".DS_Store");
            if !apple {
                return Err(404);
            }
        }
        path = fs::join(&path, part);
    }
    if path.len() > PATH_MAX {
        return Err(414);
    }
    let mut url = String::new();
    for n in names {
        url.push('/');
        url.push_str(n);
    }
    Ok(Target { share, path, url, root: names.len() == 1, apple })
}

pub fn status_of(e: Error) -> u16 {
    match -e.0 {
        2 | 20 => 404,
        1 | 13 | 30 | 40 => 403,
        28 | 122 => 507,
        36 => 414,
        _ => 409,
    }
}

/// The entry at `path` if it is one that is shown: a file or a folder, not a link, not a device.
pub fn item<'a>(path: &str, name: &'a str) -> Result<Item<'a>, u16> {
    let m = fs::metadata(path).map_err(status_of)?;
    if m.is_link || m.is_device {
        return Err(404);
    }
    let time = fs::modified(path).map(|t| t.0).unwrap_or(0);
    Ok(Item { name, dir: m.is_dir, size: if m.is_dir { 0 } else { m.size }, time })
}

/// The shown entries of a folder, folders first.
pub fn entries(path: &str) -> Result<Vec<fs::Entry>, u16> {
    let mut list = fs::read_dir(path).map_err(status_of)?;
    list.retain(|e| !e.is_link && !e.name.starts_with('.'));
    list.truncate(ENTRIES_MAX);
    Ok(list)
}

/// Removes a file, or a folder with everything in it.
pub fn remove_tree(path: &str, depth: u32) -> Result<(), u16> {
    if fs::metadata(path).map_err(status_of)?.is_dir {
        if depth >= fs::MAX_DEPTH {
            return Err(414);
        }
        for e in fs::read_dir(path).map_err(status_of)? {
            remove_tree(&fs::join(path, &e.name), depth + 1)?;
        }
    }
    fs::remove(path).map_err(status_of)
}

pub fn exists(path: &str) -> bool {
    fs::metadata(path).is_ok()
}

/// The file an upload is written to before it gets its name. Not hidden: the server may not make hidden names.
pub fn part_path(target: &str, n: u32) -> Result<String, u16> {
    let (dir, name) = target.rsplit_once('/').ok_or(403u16)?;
    let mut end = name.len().min(40);
    while !name.is_char_boundary(end) {
        end -= 1;
    }
    let path = fs::join(dir, &format!("{}~{}.part", &name[..end], n));
    if path.len() > PATH_MAX {
        Err(414)
    } else {
        Ok(path)
    }
}
