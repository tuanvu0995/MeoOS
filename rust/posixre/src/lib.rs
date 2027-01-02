//! POSIX regular expressions, basic and extended, with the GNU additions scripts use (`\+ \? \|` in the basic
//! syntax, `\w \W \s \S \b \B \< \>`, `\n \t`). See docs/system/text-tools.md.
//!
//! Matching never backtracks: all ways through the pattern are followed at once (a Pike VM), so the time is
//! bounded by pattern size times text length and the memory by the pattern size, whatever the pattern is. The
//! price is that back-references (`\1` inside a pattern) are not supported and are reported as an error.
//! The match is the leftmost one and, of those, the longest, as POSIX asks.
//!
//! Text is bytes. A character is one UTF-8 sequence; a byte that is not part of one is a character of its own.
#![no_std]

extern crate alloc;

mod parse;
mod vm;

use alloc::vec::Vec;
pub use parse::Error;

/// Capture groups a match reports, the whole match included.
pub const GROUPS: usize = 10;

/// How a pattern is written.
#[derive(Clone, Copy, Default)]
pub struct Syntax {
    /// Extended syntax (`grep -E`, `sed -E`) instead of the basic one.
    pub extended: bool,
    /// Letters match either case.
    pub ignore_case: bool,
}

/// A compiled pattern.
pub struct Regex {
    program: vm::Program,
}

/// Where a pattern and its groups matched, as byte ranges of the text.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Match {
    slots: [usize; 2 * GROUPS],
}

impl Match {
    /// Group `i`; 0 is the whole match. `None`: the group took no part.
    pub fn group(&self, i: usize) -> Option<(usize, usize)> {
        let (from, to) = (*self.slots.get(2 * i)?, *self.slots.get(2 * i + 1)?);
        (from != usize::MAX && to != usize::MAX).then_some((from, to))
    }

    pub fn start(&self) -> usize {
        self.slots[0]
    }

    pub fn end(&self) -> usize {
        self.slots[1]
    }
}

impl Regex {
    pub fn new(pattern: &str, syntax: Syntax) -> Result<Regex, Error> {
        let parsed = parse::parse(pattern, syntax)?;
        Ok(Regex { program: vm::compile(parsed, syntax.ignore_case)? })
    }

    /// The first match that starts at byte `from` or later. `^` matches only at byte 0, so a later `from` can be
    /// used to look for further matches in the same line.
    pub fn find_at(&self, text: &[u8], from: usize) -> Option<Match> {
        vm::run(&self.program, text, from)
    }

    pub fn find(&self, text: &[u8]) -> Option<Match> {
        self.find_at(text, 0)
    }

    pub fn is_match(&self, text: &[u8]) -> bool {
        self.find(text).is_some()
    }

    /// The matches in `text` from left to right, none overlapping; an empty match right after another is left
    /// out, as sed and grep do.
    pub fn find_all(&self, text: &[u8]) -> Vec<Match> {
        let mut out: Vec<Match> = Vec::new();
        let mut from = 0;
        while from <= text.len() {
            let Some(m) = self.find_at(text, from) else { break };
            let empty = m.start() == m.end();
            if !(empty && out.last().is_some_and(|last| last.end() == m.start())) {
                out.push(m);
            }
            from = if empty { m.end() + char_at(text, m.end()).map_or(1, |(_, n)| n) } else { m.end() };
        }
        out
    }
}

/// The character at byte `at` and its length; bytes that are not UTF-8 count one by one, above U+10FFFF.
pub fn char_at(text: &[u8], at: usize) -> Option<(u32, usize)> {
    let first = *text.get(at)?;
    let need = match first {
        0..=0x7f => return Some((first as u32, 1)),
        0xc2..=0xdf => 2,
        0xe0..=0xef => 3,
        0xf0..=0xf4 => 4,
        _ => 1,
    };
    let valid = text.get(at..at + need).and_then(|s| core::str::from_utf8(s).ok()).and_then(|s| s.chars().next());
    Some(match valid {
        Some(c) if need > 1 => (c as u32, need),
        _ => (0x11_0000 + first as u32, 1),
    })
}
