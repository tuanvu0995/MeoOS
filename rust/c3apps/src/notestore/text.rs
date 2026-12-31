//! Pure text rules of the note store: title and preview of a note, file names made from titles, and the
//! case-insensitive search. No file access.

use super::{EXT, PREVIEW_MAX, STEM_MAX, UNTITLED};
use alloc::string::String;

/// The longest prefix of `s` of at most `max` bytes that ends on a character boundary.
pub(super) fn cut(s: &str, max: usize) -> &str {
    let mut n = s.len().min(max);
    while !s.is_char_boundary(n) {
        n -= 1;
    }
    &s[..n]
}

/// The longest prefix of `bytes` that is valid UTF-8.
pub(super) fn valid_prefix(bytes: &[u8]) -> &str {
    match core::str::from_utf8(bytes) {
        Ok(s) => s,
        Err(e) => core::str::from_utf8(&bytes[..e.valid_up_to()]).unwrap_or(""),
    }
}

/// A line without its Markdown heading marks and surrounding spaces.
pub(super) fn plain(line: &str) -> &str {
    line.trim_start_matches(|c: char| c == '#' || c.is_whitespace()).trim_end()
}

/// The title of a note (its first non-empty line, without leading `#` and spaces) and its preview (the next
/// non-empty line, cut to `PREVIEW_MAX`). Either is `""` when the text has no such line.
pub fn title_and_preview(text: &str) -> (&str, &str) {
    let mut lines = text.lines().map(plain).filter(|l| !l.is_empty());
    let title = lines.next().unwrap_or("");
    (title, cut(lines.next().unwrap_or(""), PREVIEW_MAX).trim_end())
}

/// The title of a note; see `title_and_preview`.
pub fn title_of(text: &str) -> &str {
    title_and_preview(text).0
}

/// A title or folder name made safe as a file name: without `/ \ : * ? " < > |` and control characters,
/// without leading dots and spaces, cut to `STEM_MAX` bytes on a character boundary. May be empty.
pub(super) fn clean(name: &str) -> String {
    let kept: String = name.chars().filter(|&c| !c.is_control() && !"/\\:*?\"<>|".contains(c)).collect();
    let trimmed = kept.trim_start_matches(|c: char| c == '.' || c == ' ').trim_end();
    String::from(cut(trimmed, STEM_MAX).trim_end())
}

/// The file name stem a note with this title gets (`Untitled` when nothing usable is left).
pub fn file_stem(title: &str) -> String {
    let s = clean(title);
    if s.is_empty() {
        String::from(UNTITLED)
    } else {
        s
    }
}

/// True for a file name the store shows as a note: `*.md` and not hidden.
pub(super) fn visible(name: &str) -> bool {
    !name.starts_with('.') && name.len() > EXT.len() && name.ends_with(EXT)
}

pub(super) fn is_tmp(name: &str) -> bool {
    name.starts_with('.') && name.ends_with(".tmp")
}

/// True when `folder` may name a folder of notes: the root (`""`) or a plain, not hidden name.
pub(super) fn valid_folder(folder: &str) -> bool {
    !folder.starts_with('.') && !folder.contains('/')
}

/// The stem of a note file name (`name` ends in `.md`).
pub(super) fn stem_of(name: &str) -> &str {
    name.strip_suffix(EXT).unwrap_or(name)
}

pub(super) fn file_name(path: &str) -> &str {
    path.rsplit('/').next().unwrap_or(path)
}

/// True when a file named `stem` already carries the name wanted for its title: `want` or `want N`.
pub(super) fn stem_matches(stem: &str, want: &str) -> bool {
    match stem.strip_prefix(want) {
        Some("") => true,
        Some(rest) => {
            rest.strip_prefix(' ').is_some_and(|n| !n.is_empty() && n.bytes().all(|b| b.is_ascii_digit()))
        }
        None => false,
    }
}

pub(super) fn lower(s: &str) -> String {
    s.chars().flat_map(char::to_lowercase).collect()
}

/// Byte offset of the first case-insensitive match of `needle` (already lower case) in `hay`.
/// Characters are compared after `char::to_lowercase`; composed and decomposed forms are not unified.
pub(super) fn find_ci(hay: &str, needle: &[char]) -> Option<usize> {
    hay.char_indices().map(|(i, _)| i).find(|&i| {
        let mut h = hay[i..].chars().flat_map(char::to_lowercase);
        needle.iter().all(|&n| h.next() == Some(n))
    })
}
