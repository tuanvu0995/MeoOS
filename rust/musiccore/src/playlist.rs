//! Playlists are M3U8 files, which other players read too. What this app does not know in them is kept.
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use core::fmt::Write;

use crate::path::{cut, is_in, relative, resolve, split};

/// More songs than this are not read.
pub const MAX_ENTRIES: usize = 50_000;
/// Longest name of a playlist, in bytes. The file name is this and `.m3u8`.
pub const MAX_NAME: usize = 100;

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Entry {
    /// Absolute path, or an address with `://`.
    pub path: String,
    /// "Artist - Title" as the file has it. Shown when the song is not found.
    pub label: String,
    pub seconds: Option<u32>,
    /// Lines of other programs that belong to this song.
    pub other: Vec<String>,
}

impl Entry {
    /// None when the path cannot be written to a playlist.
    pub fn new(path: &str, label: &str, seconds: Option<u32>) -> Option<Entry> {
        let label = label.replace(['\n', '\r'], " ");
        (!path.contains(['\n', '\r'])).then(|| Entry {
            path: path.to_string(),
            label,
            seconds,
            other: Vec::new(),
        })
    }
}

fn decode_line(line: &[u8]) -> String {
    match core::str::from_utf8(line) {
        Ok(s) => s.to_string(),
        // old .m3u files are in Latin-1
        Err(_) => line.iter().map(|&b| char::from(b)).collect(),
    }
}

/// `%20` and the like, as in file:// addresses.
fn unescape(text: &str) -> String {
    let digit = |b: Option<&u8>| b.and_then(|&b| char::from(b).to_digit(16));
    let bytes = text.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        match (bytes[i], digit(bytes.get(i + 1)), digit(bytes.get(i + 2))) {
            (b'%', Some(a), Some(b)) => {
                out.push((a * 16 + b) as u8);
                i += 3;
            }
            (b, ..) => {
                out.push(b);
                i += 1;
            }
        }
    }
    decode_line(&out)
}

/// Reads a playlist that lies in `folder`.
pub fn read(data: &[u8], folder: &str) -> Vec<Entry> {
    let data = data.strip_prefix(b"\xef\xbb\xbf").unwrap_or(data);
    let mut entries = Vec::new();
    let mut entry = Entry::default();
    // lines end with \n, \r\n or, in very old files, \r
    for line in data.split(|b| b"\r\n".contains(b)) {
        let line = &*decode_line(line);
        if line.trim().is_empty() || line.starts_with("#EXTM3U") {
            continue;
        }
        if let Some(info) = line.strip_prefix("#EXTINF:") {
            let (seconds, label) = info.split_once(',').unwrap_or((info, ""));
            // the number can be -1 for "unknown", have a fraction, or attributes behind it
            entry.seconds = seconds.split(['.', ' ']).next().and_then(|s| s.parse().ok());
            entry.label = label.trim().to_string();
        } else if line.starts_with('#') {
            entry.other.push(line.to_string());
        } else {
            entry.path = if let Some(path) = line.strip_prefix("file://") {
                // there may be a host name before the path
                resolve("/", &unescape(&path[path.find('/').unwrap_or(0)..]))
            } else if line.contains("://") {
                line.to_string()
            } else if !line.contains('/') && line.contains('\\') {
                resolve(folder, &line.replace('\\', "/"))
            } else {
                resolve(folder, line)
            };
            let entry = core::mem::take(&mut entry);
            // empty: the line named the root folder
            if !entry.path.is_empty() {
                entries.push(entry);
            }
            if entries.len() == MAX_ENTRIES {
                break;
            }
        }
    }
    entries
}

/// The file for a playlist that lies in `folder`. Songs under the parent of `folder` get relative paths, so that
/// the music folder can move as a whole.
pub fn write(entries: &[Entry], folder: &str) -> String {
    let music = split(folder).0;
    let mut out = String::from("#EXTM3U\n");
    for e in entries {
        for line in &e.other {
            let _ = writeln!(out, "{line}");
        }
        if e.seconds.is_some() || !e.label.is_empty() {
            let _ = match e.seconds {
                Some(s) => writeln!(out, "#EXTINF:{s},{}", e.label),
                None => writeln!(out, "#EXTINF:-1,{}", e.label),
            };
        }
        if e.path.starts_with('/') && is_in(music, &e.path) {
            let path = relative(folder, &e.path);
            // `./` where the name alone could be taken for a comment or a Windows path
            let _ = writeln!(
                out,
                "{}{path}",
                if path.contains('/') && !path.starts_with('#') {
                    ""
                } else {
                    "./"
                }
            );
        } else {
            let _ = writeln!(out, "{}", e.path);
        }
    }
    out
}

/// Turns what the user typed into a playlist name that can be a file name. None when nothing is left.
pub fn clean_name(typed: &str) -> Option<String> {
    let name: String = typed
        .chars()
        .filter(|c| !c.is_control())
        .map(|c| if c == '/' { '-' } else { c })
        .collect();
    let name = cut(name.trim().trim_start_matches('.').trim_start(), MAX_NAME).trim_end();
    (!name.is_empty()).then(|| name.to_string())
}

/// `name`, or `name 2`, `name 3`... if a playlist of that name exists.
pub fn free_name(name: &str, exists: impl Fn(&str) -> bool) -> String {
    let mut candidate = name.to_string();
    let mut n = 2u32;
    while exists(&candidate) {
        let end = format!(" {n}");
        candidate = format!("{}{end}", cut(name, MAX_NAME - end.len()).trim_end());
        n += 1;
    }
    candidate
}

/// Moves the items at `picked` (in rising order) together to before the item that is at `to` now, as dragging
/// does. Returns where the first of them is afterwards.
pub fn move_items<T>(items: &mut Vec<T>, picked: &[usize], to: usize) -> usize {
    let mut moved = Vec::with_capacity(picked.len());
    let mut kept = Vec::with_capacity(items.len());
    let mut at = 0;
    for (i, item) in items.drain(..).enumerate() {
        if picked.binary_search(&i).is_ok() {
            moved.push(item);
        } else {
            at += usize::from(i < to);
            kept.push(item);
        }
    }
    kept.splice(at..at, moved);
    *items = kept;
    at
}
