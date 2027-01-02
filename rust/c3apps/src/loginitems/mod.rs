//! Login items: the apps a user's session starts again after signing in, one program name per line in
//! `<home>/.login-items`. The session (`login_items()` in gui/session.c) runs each as `<name> --restore` and
//! decides what it accepts; an app only adds and removes its own name here. See docs/ui/login-lock.md.
//! Tested on the host (tools/test-notes.sh).

use crate::notestore::{Result, Storage};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The limits of gui/session.c (`LOGIN_ITEMS_MAX`, `LOGIN_ITEMS_SIZE`).
const MAX_ITEMS: usize = 8;
const MAX_BYTES: usize = 512;
const FILE: &str = ".login-items";

fn path(home: &str) -> String {
    format!("{}/{FILE}", home.trim_end_matches('/'))
}

/// The names in the file; none when there is no file or it cannot be read.
fn load<F: Storage>(fs: &F, home: &str) -> Vec<String> {
    let bytes = fs.read(&path(home), MAX_BYTES).unwrap_or_default();
    let text = core::str::from_utf8(&bytes).unwrap_or("");
    text.lines().filter(|l| !l.is_empty()).take(MAX_ITEMS).map(String::from).collect()
}

/// Write through a temporary file and a rename, so that the old or the new file is there.
fn store<F: Storage>(fs: &F, home: &str, items: &[String]) -> Result<()> {
    let text: String = items.iter().map(|name| format!("{name}\n")).collect();
    let tmp = format!("{}.tmp", path(home));
    fs.write(&tmp, text.as_bytes()).and_then(|_| fs.rename(&tmp, &path(home)))
}

/// Add `name` unless it is there. A full list stays as it is.
pub fn add<F: Storage>(fs: &F, home: &str, name: &str) -> Result<()> {
    let mut items = load(fs, home);
    if items.len() >= MAX_ITEMS || items.iter().any(|i| i == name) {
        return Ok(());
    }
    items.push(String::from(name));
    store(fs, home, &items)
}

/// Remove `name`; nothing is written when it is not there.
pub fn remove<F: Storage>(fs: &F, home: &str, name: &str) -> Result<()> {
    let mut items = load(fs, home);
    let before = items.len();
    items.retain(|i| i != name);
    if items.len() == before {
        return Ok(());
    }
    store(fs, home, &items)
}

#[cfg(test)]
mod tests;
