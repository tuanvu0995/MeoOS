//! The folders a user pinned to the sidebar of Files: a small text file in Files' data folder, one path on each
//! line. Whoever renames, moves or removes a folder tells it here (Files does, a desktop can), and every open
//! window learns of a change through the settings version.

use crate::drag_rules as rules;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::{fs, sandbox, settings};

/// Counts the changes of the file, so that other windows wake and read it again.
pub const KEY_PINS: &str = "files.pins";

fn folder() -> String {
    format!("{}/.appdata/files", sandbox::home_dir().trim_end_matches('/'))
}

/// The pinned folders, in the order of their rows; none when there is no file or it cannot be read.
pub fn load() -> Vec<String> {
    let data = fs::read(&format!("{}/pins", folder())).unwrap_or_default();
    rules::parse(&String::from_utf8_lossy(&data))
}

/// Write the list (all at once, through a temporary file) and tell the other windows. False: not saved.
pub fn store(pins: &[String]) -> bool {
    let folder = folder();
    if let Some((parent, _)) = folder.rsplit_once('/') {
        let _ = fs::create_dir(parent); // fails when it exists, which is fine
    }
    let _ = fs::create_dir(&folder);
    if fs::save(&format!("{}/pins", folder), rules::format_pins(pins).as_bytes()).is_err() {
        return false;
    }
    settings::set_int(KEY_PINS, settings::get_int(KEY_PINS, 0).wrapping_add(1));
    true
}

/// `old` was renamed or moved to `new`.
pub fn renamed(old: &str, new: &str) {
    let mut pins = load();
    if rules::renamed(&mut pins, old, new) {
        store(&pins);
    }
}

/// `gone` was moved to the Trash.
pub fn removed(gone: &str) {
    let mut pins = load();
    if rules::removed(&mut pins, gone) {
        store(&pins);
    }
}
