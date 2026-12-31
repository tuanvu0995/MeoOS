//! Paths of the archive programs: making them absolute, naming entries, and the folders nothing is extracted into.
//! Pure functions, tested on a host: tools/arctool-test.sh.

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;

/// Folders that belong to the system. Archives are never extracted into them, not even by root.
const SYSTEM: [&str; 7] = ["bin", "data", "dev", "etc", "proc", "system", "var"];

/// The parts of `path` with `.` and `..` resolved; a `..` with nothing left to take away is dropped.
fn parts(path: &str) -> Vec<&str> {
    let mut out = Vec::new();
    for part in path.split('/') {
        match part {
            "" | "." => {}
            ".." => drop(out.pop()),
            part => out.push(part),
        }
    }
    out
}

/// `path` as an absolute path without `.`, `..` and double slashes; a relative one starts at `cwd`.
pub fn absolute(cwd: &str, path: &str) -> String {
    let mut full = String::new();
    if !path.starts_with('/') {
        full.push_str(cwd);
        full.push('/');
    }
    full.push_str(path);
    let mut out = String::from("/");
    out.push_str(&parts(&full).join("/"));
    out
}

/// The name a file or folder gets inside an archive: the path as given, relative and without `..`. Empty for a
/// path that names no folder of its own, such as `.`: then the contents are stored.
pub fn stored_name(path: &str) -> String {
    parts(path).join("/")
}

/// Whether the absolute, normalized `path` is a system folder or lies in one.
pub fn in_system_folder(path: &str) -> bool {
    parts(path).first().is_some_and(|top| SYSTEM.contains(top))
}

/// Whether extraction must not create or replace `path`: in a system folder, or directly in the root folder.
pub fn is_protected(path: &str) -> bool {
    in_system_folder(path) || parts(path).len() < 2
}

/// The folder that holds `path`.
pub fn folder_of(path: &str) -> &str {
    match path.rfind('/') {
        Some(0) | None => "/",
        Some(i) => &path[..i],
    }
}

/// The last part of `path`.
pub fn name_of(path: &str) -> &str {
    path.trim_end_matches('/').rsplit('/').next().unwrap_or("")
}

/// Whether gzip takes a file of this name for compressed already.
pub fn is_gzip_name(name: &str) -> bool {
    name.ends_with(".gz") || name.ends_with(".tgz")
}

/// The name of the file unpacked from `name`: `a.gz` gives `a`, `a.tgz` gives `a.tar`; `None` for another suffix.
pub fn gunzipped_name(name: &str) -> Option<String> {
    let (stem, end) = match name.strip_suffix(".tgz") {
        Some(stem) => (stem, ".tar"),
        None => (name.strip_suffix(".gz")?, ""),
    };
    if stem.is_empty() || stem.ends_with('/') {
        return None;
    }
    let mut out = String::from(stem);
    out.push_str(end);
    Some(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn absolute_paths() {
        assert_eq!(absolute("/home/a", "x/./y//z"), "/home/a/x/y/z");
        assert_eq!(absolute("/home/a", "../b"), "/home/b");
        assert_eq!(absolute("/home/a", "/tmp/../etc"), "/etc");
        assert_eq!(absolute("/", "../../.."), "/");
        assert_eq!(absolute("/tmp", "."), "/tmp");
    }

    #[test]
    fn names_in_archives() {
        for (path, name) in [("a/b", "a/b"), ("/tmp/x", "tmp/x"), ("../../x", "x"), ("./d/", "d"), (".", ""), ("/", "")]
        {
            assert_eq!(stored_name(path), name, "{path}");
        }
    }

    #[test]
    fn system_folders() {
        for path in ["/etc", "/etc/passwd", "/system/apps/x", "/data/apps", "/var/log", "/bin/ls", "/dev/null"] {
            assert!(in_system_folder(path) && is_protected(path), "{path}");
        }
        for path in ["/tmp/a", "/home/meo/etc", "/root/x", "/mnt/usb/data", "/etcetera/x"] {
            assert!(!is_protected(path), "{path}");
        }
        assert!(!in_system_folder("/") && is_protected("/") && is_protected("/new"));
    }

    #[test]
    fn gzip_names() {
        assert_eq!(gunzipped_name("/a/b.txt.gz").as_deref(), Some("/a/b.txt"));
        assert_eq!(gunzipped_name("b.tgz").as_deref(), Some("b.tar"));
        for name in ["b.txt", ".gz", "/a/.gz", "b.GZ"] {
            assert_eq!(gunzipped_name(name), None, "{name}");
        }
        assert!(is_gzip_name("a.gz") && is_gzip_name("a.tgz") && !is_gzip_name("a.zip"));
        assert_eq!((folder_of("/a/b"), folder_of("/a"), name_of("/a/b/")), ("/a", "/", "b"));
    }
}
