//! What `devtools install` takes from outside, as pure rules (host test: tools/test_devtools.rs): where a member
//! of a package or of a Rust archive may go, and which file of a package is unpacked. No system calls.

use alloc::format;
use alloc::string::String;

/// The only folders of the system that a package may put files into.
const ROOTS: [&str; 4] = ["usr", "lib", "lib64", "bin"];
/// What is not unpacked: the same rule as `kept()` in tools/devtools-list.py.
const SKIPPED: [&str; 8] = ["usr/share/doc", "usr/share/man", "usr/share/info", "usr/share/locale", "usr/share/lintian",
                            "usr/share/bash-completion", "etc", "var"];

/// What becomes of a file of a package.
#[derive(Debug, PartialEq)]
pub enum Place {
    At(String),
    Skip,
    /// A name no Debian package has: the install stops.
    Refuse,
}

/// `name` without a leading "./"; None for a name no package has.
fn plain(name: &str) -> Option<&str> {
    // a line break would add a line of its own to the record of what was made
    if name.contains(['\n', '\r']) {
        return None;
    }
    let name = name.strip_prefix("./").unwrap_or(name);
    (!name.starts_with('/') && !name.split('/').any(|part| part == "..")).then_some(name)
}

/// The place of the file that an archive of the Rust release calls `name`: "<archive>/<component>/<path>". The
/// toolchain goes into /usr, so that rustc finds its libraries beside itself; the rest of an archive is its
/// installer and documentation. The same rule as `placed()` in tools/devtools-rust-list.py.
pub fn place_rust(name: &str) -> Place {
    let Some(name) = plain(name) else { return Place::Refuse };
    match name.splitn(3, '/').nth(2) {
        Some(path) if !path.ends_with('/') && ["bin/", "lib/", "libexec/"].iter().any(|f| path.starts_with(f)) => {
            Place::At(format!("/usr/{path}"))
        }
        _ => Place::Skip,
    }
}

/// The place of the file that the archive of the App SDK calls `name`: "meoos-sdk-<commit>/<path>", all below one
/// folder of its own.
pub fn place_sdk(name: &str) -> Place {
    let Some(name) = plain(name) else { return Place::Refuse };
    match name.split_once('/') {
        Some((_, path)) if !path.is_empty() && !path.ends_with('/') => Place::At(format!("/usr/share/meoapp/{path}")),
        _ => Place::Skip,
    }
}

/// The place of the file that a package calls `name`.
pub fn place(name: &str) -> Place {
    let Some(name) = plain(name) else { return Place::Refuse };
    let below = |folder: &str| name.strip_prefix(folder).is_some_and(|rest| rest.starts_with('/'));
    if !ROOTS.iter().any(|r| below(r)) || name.ends_with('/') || SKIPPED.iter().any(|s| name == *s || below(s)) {
        return Place::Skip;
    }
    Place::At(format!("/{name}"))
}

/// The disk, as far as taking a package needs it.
pub trait Store {
    /// Copy `from` into the new file `to`, which only its owner may read; no more than `max` bytes.
    fn copy(&mut self, from: &str, to: &str, max: u64) -> Result<(), String>;
    /// Is the file at `path` the package the list names?
    fn matches(&mut self, path: &str) -> bool;
    fn remove(&mut self, path: &str);
}

/// Take the package of `size` bytes at `original`, in a folder that others may write, to `ours`, in a folder that
/// only root may write. The answer is the path to unpack: the file that was checked, which nobody else can change.
pub fn take<'a>(store: &mut impl Store, original: &str, ours: &'a str, size: u64) -> Result<Option<&'a str>, String> {
    if let Err(e) = store.copy(original, ours, size) {
        store.remove(ours);
        return Err(e);
    }
    if store.matches(ours) {
        return Ok(Some(ours));
    }
    store.remove(ours);
    Ok(None)
}
