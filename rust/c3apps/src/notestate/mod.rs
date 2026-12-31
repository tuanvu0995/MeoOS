//! What the Notes and Sticky Notes apps decide without drawing anything: when to save, which sticky notes
//! are open and where. Tested on the host (tools/test-notes.sh).

use crate::notestore::{Result, Storage};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

mod windows;
pub use windows::{Size, StickyState, Windows, COLORS};

/// A note is saved this long after the last change to it.
pub const SAVE_DELAY_MS: u32 = 1000;

/// When the text being edited has to be written. The app calls `changed` for every change, saves when
/// `due` says so, and also at once when it leaves the note.
#[derive(Default)]
pub struct Autosave {
    last_change: Option<u32>,
}

impl Autosave {
    pub fn changed(&mut self, now_ms: u32) {
        self.last_change = Some(now_ms);
    }
    /// Is there a change that was not saved?
    pub fn pending(&self) -> bool {
        self.last_change.is_some()
    }
    /// Milliseconds until the save is due (0: now).
    pub fn wait_ms(&self, now_ms: u32) -> u32 {
        self.last_change.map_or(SAVE_DELAY_MS, |t| SAVE_DELAY_MS.saturating_sub(now_ms.wrapping_sub(t)))
    }
    pub fn due(&self, now_ms: u32) -> bool {
        self.last_change.is_some_and(|t| now_ms.wrapping_sub(t) >= SAVE_DELAY_MS)
    }
    /// The text was written, or thrown away.
    pub fn clear(&mut self) {
        self.last_change = None;
    }
}

/// The bytes to select for a search match that starts at `offset`: as many characters as the query has,
/// clipped to the text. (The search ignores case, so the match can differ from the query byte by byte.)
pub fn match_range(text: &str, offset: usize, query: &str) -> (usize, usize) {
    let mut start = offset.min(text.len());
    while !text.is_char_boundary(start) {
        start -= 1;
    }
    let len = text[start..].char_indices().nth(query.chars().count()).map_or(text.len() - start, |(i, _)| i);
    (start, start + len)
}

/// The tasks called `name` other than `me`, from the text of `/proc/tasks`, whose columns are
/// `PID PRI STATE STACK_USED STACK_SIZE RUNTIME_MS NAME ESSENTIAL` (fs/proc.c).
pub fn other_tasks(tasks: &str, name: &str, me: i32) -> Vec<i32> {
    tasks
        .lines()
        .skip(1)
        .filter_map(|line| {
            let mut words = line.split_ascii_whitespace();
            let pid: i32 = words.next()?.parse().ok()?;
            (words.nth(5)? == name && pid != me).then_some(pid)
        })
        .collect()
}

/// Where Sticky Notes keeps its window state, below the home folder.
pub const STATE_DIR: [&str; 2] = [".appdata", "sticky-notes"];
const STATE_FILE: &str = "windows.conf";

fn state_dir<F: Storage>(fs: &F, home: &str) -> Result<String> {
    let mut dir = String::from(home.trim_end_matches('/'));
    for part in STATE_DIR {
        dir = format!("{dir}/{part}");
        if fs.stat(&dir).is_none() {
            fs.create_dir(&dir)?;
        }
    }
    Ok(dir)
}

/// The stored window state; empty when there is none or it cannot be read.
pub fn load_windows<F: Storage>(fs: &F, home: &str) -> Windows {
    let path = format!("{}/{}/{}/{STATE_FILE}", home.trim_end_matches('/'), STATE_DIR[0], STATE_DIR[1]);
    let bytes = fs.read(&path, 16 * 1024).unwrap_or_default();
    Windows::parse(core::str::from_utf8(&bytes).unwrap_or(""))
}

/// Write the window state through a temporary file and a rename, so that the old or the new file is there.
pub fn save_windows<F: Storage>(fs: &F, home: &str, windows: &Windows) -> Result<()> {
    let dir = state_dir(fs, home)?;
    let tmp = format!("{dir}/.{STATE_FILE}.tmp");
    let data: Vec<u8> = windows.to_text().into_bytes();
    fs.write(&tmp, &data).and_then(|_| fs.rename(&tmp, &format!("{dir}/{STATE_FILE}")))
}

#[cfg(test)]
mod tests;
