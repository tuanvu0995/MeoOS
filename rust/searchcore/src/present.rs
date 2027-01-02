//! What the box shows besides the names: the place of a file, where the groups of rows start and how high
//! the window is (docs/ui/search.md, "Box").

use crate::search::{Entry, Hit, Target};
use alloc::format;
use alloc::string::String;

/// Heights in pixels, from the design of the box.
pub mod size {
    /// Width of the window.
    pub const WIDTH: i32 = 480;
    /// Top of the window on the screen.
    pub const TOP: i32 = 144;
    /// The frame line, at every side.
    pub const BORDER: i32 = 1;
    /// Space above the field and below the last row, and left and right of the field.
    pub const PAD: i32 = 4;
    /// The text field.
    pub const FIELD: i32 = 20;
    /// One result, and the line "No results".
    pub const ROW: i32 = 24;
    /// The line between two groups with the space above and below it.
    pub const SPLIT: i32 = 9;
}

/// The folder that holds `path`, with `~` for the home folder.
pub fn place(path: &str, home: &str) -> String {
    let parent = match path.rfind('/') {
        Some(0) | None => "/",
        Some(at) => &path[..at],
    };
    let home = home.trim_end_matches('/');
    match parent.strip_prefix(home) {
        Some(rest) if !home.is_empty() && (rest.is_empty() || rest.starts_with('/')) => format!("~{rest}"),
        _ => String::from(parent),
    }
}

/// Apps, settings pages, files.
fn group(hit: &Hit, entries: &[Entry]) -> u8 {
    match hit.target {
        Target::Entry(i) => entries[i].setting as u8,
        Target::File { .. } => 2,
    }
}

/// True when a line stands above row `i`: it is the first of another group than the row before it.
pub fn split_above(hits: &[Hit], entries: &[Entry], i: usize) -> bool {
    i > 0 && group(&hits[i], entries) != group(&hits[i - 1], entries)
}

/// The height of the window: the field alone, with the results under it, or with the line "No results".
pub fn height(hits: &[Hit], entries: &[Entry], no_results: bool) -> i32 {
    use size::*;
    let closed = 2 * BORDER + 2 * PAD + FIELD;
    if !hits.is_empty() {
        let splits = (0..hits.len()).filter(|&i| split_above(hits, entries, i)).count() as i32;
        closed + PAD + hits.len() as i32 * ROW + splits * SPLIT
    } else if no_results {
        closed + PAD + ROW
    } else {
        closed
    }
}
