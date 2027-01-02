//! Where the films were left (docs/apps/video.md, "Where a film was left"). The front part of the app keeps the list; a
//! position comes from the player, which is not trusted, so it is only ever a number here. Plain text, one film a line,
//! the newest first:
//!
//! ```text
//! SIZE MTIME POSITION_MS PATH
//! ```

use alloc::string::String;
use alloc::vec::Vec;
use core::fmt::Write;

/// Films remembered.
pub const KEEP: usize = 50;
/// A position before this is not worth keeping.
const BEGINNING_MS: u32 = 10_000;
/// Films shorter than this always start at the beginning.
const SHORT_MS: u32 = 120_000;

/// A file as it was: a film that was changed or replaced starts at the beginning.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Film<'a> {
    pub path: &'a str,
    pub size: u64,
    /// When the content last changed, in seconds.
    pub modified: i64,
}

#[derive(Debug, PartialEq, Eq)]
struct Entry {
    path: String,
    size: u64,
    modified: i64,
    at_ms: u32,
}

impl Entry {
    fn is(&self, film: &Film) -> bool {
        self.path == film.path && self.size == film.size && self.modified == film.modified
    }

    fn parse(line: &str) -> Option<Entry> {
        let mut fields = line.splitn(4, ' ');
        let size = fields.next()?.parse().ok()?;
        let modified = fields.next()?.parse().ok()?;
        let at_ms = fields.next()?.parse().ok()?;
        let path = fields.next().filter(|p| p.starts_with('/'))?;
        Some(Entry { path: path.into(), size, modified, at_ms })
    }
}

#[derive(Debug, Default, PartialEq, Eq)]
pub struct Positions {
    films: Vec<Entry>,
}

impl Positions {
    /// The stored text; lines that are not entries are left out.
    pub fn parse(text: &str) -> Positions {
        Positions { films: text.lines().filter_map(Entry::parse).take(KEEP).collect() }
    }

    pub fn save(&self) -> String {
        let mut text = String::new();
        for e in &self.films {
            let _ = writeln!(text, "{} {} {} {}", e.size, e.modified, e.at_ms, e.path);
        }
        text
    }

    /// Where to start `film`, in milliseconds; 0 for the beginning.
    pub fn start(&self, film: &Film) -> u32 {
        self.films.iter().find(|e| e.is(film)).map_or(0, |e| e.at_ms)
    }

    /// The film is at `at_ms` of `total_ms`. Near its start and in its last twentieth, where it counts as seen, and
    /// for a short film there is nothing to remember, and what was is forgotten. True when the list changed.
    pub fn note(&mut self, film: &Film, at_ms: u32, total_ms: u32) -> bool {
        // a line cannot hold such a path
        if film.path.contains(['\n', '\r']) {
            return false;
        }
        let keep = total_ms >= SHORT_MS && at_ms >= BEGINNING_MS && at_ms < total_ms - total_ms / 20;
        let old = self.films.iter().position(|e| e.path == film.path);
        if keep && old == Some(0) && self.films[0].is(film) && self.films[0].at_ms == at_ms {
            return false;
        }
        if let Some(i) = old {
            self.films.remove(i);
        }
        if keep {
            let (path, size, modified) = (film.path.into(), film.size, film.modified);
            self.films.insert(0, Entry { path, size, modified, at_ms });
            self.films.truncate(KEEP);
        }
        keep || old.is_some()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::format;

    const HOUR: u32 = 3_600_000;

    fn film(path: &str) -> Film<'_> {
        Film { path, size: 1000, modified: 77 }
    }

    #[test]
    fn a_position_is_kept_and_found_again() {
        let mut list = Positions::default();
        assert!(list.note(&film("/a film.webm"), 600_000, HOUR));
        assert!(!list.note(&film("/a film.webm"), 600_000, HOUR), "nothing new to write");
        let read = Positions::parse(&list.save());
        assert_eq!(read, list);
        assert_eq!(read.start(&film("/a film.webm")), 600_000);
        assert_eq!(read.start(&film("/other.webm")), 0);
        // a changed file is another film
        assert_eq!(read.start(&Film { size: 1001, ..film("/a film.webm") }), 0);
        assert_eq!(read.start(&Film { modified: 78, ..film("/a film.webm") }), 0);
    }

    #[test]
    fn the_start_the_end_and_short_films_are_not_kept() {
        let mut list = Positions::default();
        for (at, total) in [(9_999, HOUR), (HOUR - HOUR / 20, HOUR), (HOUR, HOUR), (60_000, 119_999)] {
            assert!(!list.note(&film("/a"), at, total), "{at} of {total}");
        }
        assert!(list.note(&film("/a"), 10_000, 120_000));
        assert!(list.note(&film("/a"), 119_000, 120_000), "seen to the end: forgotten");
        assert_eq!(list, Positions::default());
    }

    #[test]
    fn the_last_fifty_films() {
        let mut list = Positions::default();
        for i in 0..60 {
            list.note(&film(&format!("/{i}")), 20_000, HOUR);
        }
        assert_eq!(list.films.len(), KEEP);
        assert_eq!(list.start(&film("/9")), 0);
        assert_eq!(list.start(&film("/10")), 20_000);
        // one watched again is the newest
        list.note(&film("/10"), 30_000, HOUR);
        list.note(&film("/new"), 30_000, HOUR);
        assert_eq!(list.start(&film("/10")), 30_000);
        assert_eq!(list.start(&film("/11")), 0);
    }

    #[test]
    fn damaged_text_gives_what_can_be_read() {
        let text = "x\n\n1 2 3\n1 2 3 relative\n1000 77 50000 /good\n99999999999999999999999 1 1 /big\n1 2 -3 /n\n";
        let list = Positions::parse(text);
        assert_eq!(list.films.len(), 1);
        assert_eq!(list.start(&film("/good")), 50_000);
        assert!(!Positions::default().note(&film("/two\nlines"), 20_000, HOUR));
    }
}
