//! The rules of dropping files and of the pinned folders, without the file system: what a drop on a folder
//! does, where "between two rows" is, and the list of pins and its file. Tested on the development computer
//! (`tools/test_drag_rules.rs`).

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The most folders that can be pinned.
pub const PIN_MAX: usize = 32;

/// What a drop into a folder does.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Verdict {
    Refused,
    Move,
    Copy,
}

/// The folder a path is in.
fn parent(path: &str) -> &str {
    match path.rfind('/') {
        Some(0) | None => "/",
        Some(i) => &path[..i],
    }
}

/// Is `path` the folder `dir` itself or inside it?
pub fn within(path: &str, dir: &str) -> bool {
    path == dir || path.strip_prefix(dir).is_some_and(|rest| rest.starts_with('/') || dir == "/")
}

/// A path that came from another program is used only if it is absolute and says where it is without `.`,
/// `..` or empty parts.
pub fn acceptable(path: &str) -> bool {
    path.len() > 1 && path.starts_with('/') && !path.contains('\0') && path[1..].split('/').all(|p| !p.is_empty() && p != "." && p != "..")
}

/// What dropping `sources` into the folder `into` does. `same_drive`: they are on the drive of `into`;
/// `copy`, `shift`: Ctrl or Shift is held.
pub fn verdict(sources: &[String], into: &str, same_drive: bool, copy: bool, shift: bool) -> Verdict {
    if sources.is_empty() || !sources.iter().all(|s| acceptable(s)) {
        return Verdict::Refused;
    }
    // a folder on itself or into its own subfolder
    if sources.iter().any(|s| within(into, s)) {
        return Verdict::Refused;
    }
    // items that are in the folder already: nothing to do, unless a second one of each is asked for
    if !copy && sources.iter().all(|s| parent(s) == into) {
        return Verdict::Refused;
    }
    if copy {
        Verdict::Copy
    } else if shift || same_drive {
        Verdict::Move
    } else {
        Verdict::Copy
    }
}

/// What is held and what the source of a drag allows.
#[derive(Clone, Copy)]
pub struct Held {
    /// Ctrl and Shift.
    pub copy: bool,
    pub shift: bool,
    pub can_move: bool,
    pub can_copy: bool,
}

/// What a drag of `sources` over the folder `into` does now, for Files and the desktop: [`verdict`] with the
/// drives looked up (`drive` tells the drive a path is on) and the source's limits kept.
pub fn judge(sources: &[String], into: &str, mut drive: impl FnMut(&str) -> u32, held: Held) -> Verdict {
    let same = sources.first().is_some_and(|p| drive(p) == drive(into));
    match verdict(sources, into, same, held.copy, held.shift) {
        // a source that only allows one of the two
        Verdict::Move if !held.can_move => Verdict::Copy,
        Verdict::Copy if !held.can_copy => Verdict::Move,
        v => v,
    }
}

/// Where a drag of folders over a row of height `height`, `y` pixels below its top, would pin: before the
/// row (`Some(false)`), after it (`Some(true)`), or on the folder itself (`None`).
pub fn between(y: i32, height: i32) -> Option<bool> {
    if y < height / 4 {
        Some(false)
    } else if y >= height - height / 4 {
        Some(true)
    } else {
        None
    }
}

/// Pin `path` before the pin at `at`; a folder that is pinned already moves there. False when the list is
/// full or the path cannot be kept.
pub fn pin(pins: &mut Vec<String>, path: &str, at: usize) -> bool {
    if !acceptable(path) && path != "/" || path.contains('\n') {
        return false;
    }
    let mut at = at.min(pins.len());
    if let Some(old) = pins.iter().position(|p| p == path) {
        pins.remove(old);
        if old < at {
            at -= 1;
        }
    } else if pins.len() >= PIN_MAX {
        return false;
    }
    pins.insert(at, String::from(path));
    true
}

/// `old` is now `new`: the pins of it and of the folders inside it follow. True when a pin changed.
pub fn renamed(pins: &mut Vec<String>, old: &str, new: &str) -> bool {
    let mut changed = false;
    for p in pins.iter_mut() {
        if within(p, old) {
            *p = format!("{}{}", new, &p[old.len()..]);
            changed = true;
        }
    }
    if changed {
        // a folder that was pinned at both places has one row
        let mut seen: Vec<String> = Vec::new();
        pins.retain(|p| {
            let first = !seen.contains(p);
            seen.push(p.clone());
            first
        });
    }
    changed
}

/// The folder `gone` and what is in it went away (to the Trash): their pins go. True when one did.
pub fn removed(pins: &mut Vec<String>, gone: &str) -> bool {
    let before = pins.len();
    pins.retain(|p| !within(p, gone));
    pins.len() != before
}

/// The pins of the file's text: one path on each line. Lines that are no path are left out, as are second
/// ones and those past the limit.
pub fn parse(text: &str) -> Vec<String> {
    let mut pins: Vec<String> = Vec::new();
    for line in text.lines() {
        if pins.len() < PIN_MAX && (acceptable(line) || line == "/") && !pins.iter().any(|p| p == line) {
            pins.push(String::from(line));
        }
    }
    pins
}

pub fn format_pins(pins: &[String]) -> String {
    pins.iter().map(|p| format!("{}\n", p)).collect()
}
