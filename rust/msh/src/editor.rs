//! UTF-8 line editing and terminal rendering. The caller supplies terminal width and completion candidates.
use alloc::string::{String, ToString};
use alloc::vec::Vec;

/// Terminal input decoded by the host.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Key {
    Char(char),
    Left,
    Right,
    Home,
    End,
    Up,
    Down,
    Delete,
    Backspace,
    Enter,
    Tab,
    Ctrl(char),
    WordRight,
}

/// An editable line. Cursor positions are UTF-8 byte offsets at character boundaries.
pub struct Editor {
    pub line: String,
    pub cursor: usize,
    history: Vec<String>,
    position: usize,
    draft: String,
    suggestions: bool,
}

fn combining(c: char) -> bool {
    matches!(c as u32, 0x0300..=0x036f | 0x1ab0..=0x1aff | 0x1dc0..=0x1dff | 0x20d0..=0x20ff | 0xfe20..=0xfe2f)
}

fn previous(s: &str, pos: usize) -> usize {
    let mut it = s[..pos].char_indices().rev();
    while let Some((i, c)) = it.next() {
        if !combining(c) {
            return i;
        }
    }
    0
}

fn next(s: &str, pos: usize) -> usize {
    let mut it = s[pos..].char_indices();
    if it.next().is_none() {
        return pos;
    }
    for (i, c) in it {
        if !combining(c) {
            return pos + i;
        }
    }
    s.len()
}

impl Editor {
    /// Start with the saved history.
    pub fn new(mut history: Vec<String>) -> Self {
        bound_history(&mut history);
        let position = history.len();
        Self {
            line: String::new(),
            cursor: 0,
            history,
            position,
            draft: String::new(),
            suggestions: true,
        }
    }

    /// Enable or disable accepting and displaying history suggestions.
    pub fn set_suggestions(&mut self, enabled: bool) {
        self.suggestions = enabled;
    }

    /// History in chronological order.
    pub fn history(&self) -> &[String] {
        &self.history
    }

    /// Accept a line, excluding blanks and consecutive duplicates.
    pub fn accept(&mut self) -> String {
        let line = core::mem::take(&mut self.line);
        if !line.is_empty() && !line.starts_with([' ', '\t']) && self.history.last() != Some(&line) {
            self.history.push(line.clone());
            bound_history(&mut self.history);
        }
        self.cursor = 0;
        self.position = self.history.len();
        self.draft.clear();
        line
    }

    /// The newest matching history line, when the cursor is at the end.
    pub fn suggestion(&self) -> &str {
        if !self.suggestions || self.line.is_empty() || self.cursor != self.line.len() {
            return "";
        }
        self.history
            .iter()
            .rev()
            .find_map(|h| h.strip_prefix(&self.line).filter(|s| !s.is_empty()))
            .unwrap_or("")
    }

    /// Insert a completion in place of the word before the cursor.
    pub fn complete(&mut self, candidates: &[String]) {
        if candidates.is_empty() {
            return;
        }
        let (start, _) = crate::display::completion_start(&self.line[..self.cursor]);
        let mut common = candidates[0].clone();
        for c in &candidates[1..] {
            let n = common
                .chars()
                .zip(c.chars())
                .take_while(|(a, b)| a == b)
                .map(|(a, _)| a.len_utf8())
                .sum();
            common.truncate(n);
        }
        self.line.replace_range(start..self.cursor, &common);
        self.cursor = start + common.len();
        if candidates.len() == 1 && !common.ends_with('/') {
            self.line.insert(self.cursor, ' ');
            self.cursor += 1;
        }
    }

    /// Apply a key. Enter and Tab are handled by the caller.
    pub fn key(&mut self, key: Key) {
        match key {
            Key::Char(c) if !c.is_control() => {
                self.line.insert(self.cursor, c);
                self.cursor += c.len_utf8();
            }
            Key::Left => self.cursor = previous(&self.line, self.cursor),
            Key::Right | Key::End | Key::Ctrl('e') if self.cursor == self.line.len() => {
                let rest = self.suggestion().to_string();
                self.line.push_str(&rest);
                self.cursor = self.line.len();
            }
            Key::Right => self.cursor = next(&self.line, self.cursor),
            Key::Home | Key::Ctrl('a') => self.cursor = 0,
            Key::End | Key::Ctrl('e') => self.cursor = self.line.len(),
            Key::Backspace => {
                let p = previous(&self.line, self.cursor);
                self.line.replace_range(p..self.cursor, "");
                self.cursor = p;
            }
            Key::Delete | Key::Ctrl('d') => {
                let n = next(&self.line, self.cursor);
                self.line.replace_range(self.cursor..n, "");
            }
            Key::Ctrl('u') | Key::Ctrl('c') => {
                self.line.clear();
                self.cursor = 0;
            }
            Key::Ctrl('k') => self.line.truncate(self.cursor),
            Key::Ctrl('w') => {
                let mut p = self.cursor;
                while p > 0 && self.line[..p].chars().last().is_some_and(char::is_whitespace) {
                    p = previous(&self.line, p);
                }
                while p > 0 && !self.line[..p].chars().last().is_some_and(char::is_whitespace) {
                    p = previous(&self.line, p);
                }
                self.line.replace_range(p..self.cursor, "");
                self.cursor = p;
            }
            Key::WordRight => {
                let rest = self.suggestion().to_string();
                let n = rest.find(char::is_whitespace).unwrap_or(rest.len());
                self.line.push_str(&rest[..n]);
                self.cursor = self.line.len();
            }
            Key::Up | Key::Down => {
                if self.position == self.history.len() {
                    self.draft = self.line.clone();
                }
                if key == Key::Up {
                    self.position = self.position.saturating_sub(1);
                } else {
                    self.position = (self.position + 1).min(self.history.len());
                }
                self.line = self.history.get(self.position).unwrap_or(&self.draft).clone();
                self.cursor = self.line.len();
            }
            _ => {}
        }
    }
}

/// Keep at most the same number of lines and bytes as the system shell.
pub fn bound_history(history: &mut Vec<String>) {
    let mut bytes: usize = history.iter().map(|s| s.len() + 1).sum();
    let mut first = 0;
    while first < history.len() && (history.len() - first > 200 || bytes > 8192) {
        bytes -= history[first].len() + 1;
        first += 1;
    }
    history.drain(..first);
}
