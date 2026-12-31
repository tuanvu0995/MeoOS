//! Paths as text, always with `/`.
use alloc::string::String;
use alloc::vec::Vec;

/// Longest path that is accepted, in bytes.
pub const MAX_PATH: usize = 4096;

/// Folder and file name. The folder of `/a` is empty.
pub fn split(path: &str) -> (&str, &str) {
    path.rsplit_once('/').unwrap_or(("", path))
}

/// `path` seen from the folder `base`, without `.` and `..`. An absolute `path` stays where it is.
pub fn resolve(base: &str, path: &str) -> String {
    let mut parts: Vec<&str> = Vec::new();
    let start = if path.starts_with('/') { "" } else { base };
    for part in start.split('/').chain(path.split('/')) {
        match part {
            "" | "." => {}
            ".." => {
                parts.pop();
            }
            p => parts.push(p),
        }
    }
    let mut out = String::with_capacity(base.len() + path.len() + 1);
    for p in parts {
        out.push('/');
        out.push_str(p);
    }
    out
}

/// The way from the folder `base` to `path`; both are absolute.
pub fn relative(base: &str, path: &str) -> String {
    let base: Vec<&str> = base.split('/').filter(|p| !p.is_empty()).collect();
    let path: Vec<&str> = path.split('/').filter(|p| !p.is_empty()).collect();
    let same = base.iter().zip(&path).take_while(|(a, b)| a == b).count();
    let mut out = String::new();
    for _ in same..base.len() {
        out.push_str("../");
    }
    for (i, p) in path[same..].iter().enumerate() {
        if i > 0 {
            out.push('/');
        }
        out.push_str(p);
    }
    out
}

/// Is `path` the folder `dir` or something in it?
pub fn is_in(dir: &str, path: &str) -> bool {
    path.strip_prefix(dir.trim_end_matches('/'))
        .is_some_and(|rest| rest.is_empty() || rest.starts_with('/'))
}

/// `text` cut to at most `max` bytes, between two characters.
pub fn cut(text: &str, max: usize) -> &str {
    let mut end = text.len().min(max);
    while !text.is_char_boundary(end) {
        end -= 1;
    }
    &text[..end]
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn there_and_back() {
        let base = "/home/meo/Music/Playlists";
        for p in [
            "/home/meo/Music/A/b.mp3",
            "/media/usb/x.mp3",
            "/home/meo/Music/Playlists/x.mp3",
            "/x.mp3",
        ] {
            assert_eq!(resolve(base, &relative(base, p)), p);
        }
        assert_eq!(relative(base, "/home/meo/Music/A/b.mp3"), "../A/b.mp3");
    }

    #[test]
    fn odd_paths() {
        assert_eq!(resolve("/a/b", "../../../../c//./d"), "/c/d");
        assert_eq!(resolve("/a", "/b/../c"), "/c");
        assert!(is_in("/a/b", "/a/b/c") && is_in("/a/b/", "/a/b") && !is_in("/a/b", "/a/bc"));
        assert_eq!(cut("đêm", 3), "đ");
    }
}
