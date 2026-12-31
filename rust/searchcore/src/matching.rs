//! How well a name fits what was typed.

use alloc::string::String;
use alloc::vec::Vec;
use textfold::{fold, fold_into};

/// What was typed, ready to compare: folded and split into words.
pub struct Query {
    whole: String,
    words: Vec<String>,
}

// Ranks, lower is better.
const EXACT: u8 = 0;
const START: u8 = 1;
const WORD_START: u8 = 2;
const INSIDE: u8 = 3;

impl Query {
    /// Folds `text` and splits it into words.
    pub fn new(text: &str) -> Self {
        let words: Vec<String> = fold(text).split_whitespace().map(String::from).collect();
        Query {
            whole: words.join(" "),
            words,
        }
    }

    /// True when no word was typed; such a query matches nothing.
    pub fn is_empty(&self) -> bool {
        self.words.is_empty()
    }

    /// True when every typed word is in `name`. `buffer` is scratch space, as for [`rank`](Query::rank).
    pub fn matches(&self, name: &str, buffer: &mut String) -> bool {
        self.rank(name, buffer).is_some()
    }

    /// The rank of `name`, or `None` when some typed word is not in it. `buffer` is scratch space that the
    /// caller keeps between calls so that matching does not allocate.
    pub(crate) fn rank(&self, name: &str, buffer: &mut String) -> Option<u8> {
        buffer.clear();
        fold_into(name, buffer);
        if self.is_empty() {
            return None;
        }
        let mut worst = 0;
        for word in &self.words {
            worst = worst.max(word_rank(buffer, word)?);
        }
        Some(if *buffer == self.whole {
            EXACT
        } else if buffer.starts_with(&self.whole) {
            START
        } else {
            worst.max(WORD_START)
        })
    }
}

/// Where `word` best occurs in `name`: at a word start, or only inside a word.
fn word_rank(name: &str, word: &str) -> Option<u8> {
    let mut found = None;
    for (at, _) in name.match_indices(word) {
        if !name[..at].chars().next_back().is_some_and(char::is_alphanumeric) {
            return Some(WORD_START);
        }
        found = Some(INSIDE);
    }
    found
}

#[cfg(test)]
mod tests {
    use super::*;

    fn rank(query: &str, name: &str) -> Option<u8> {
        Query::new(query).rank(name, &mut String::new())
    }

    #[test]
    fn ranks() {
        assert_eq!(rank("files", "Files"), Some(EXACT));
        assert_eq!(rank("fil", "Files"), Some(START));
        assert_eq!(rank("man", "Task Manager"), Some(WORD_START));
        assert_eq!(rank("ager", "Task Manager"), Some(INSIDE));
        assert_eq!(rank("xyz", "Task Manager"), None);
    }

    #[test]
    fn words_in_any_order_and_without_accents() {
        assert_eq!(rank("2026 bao cao", "Báo cáo 2026.md"), Some(WORD_START));
        assert_eq!(rank("bao cao", "Báo cáo 2026.md"), Some(START));
        assert_eq!(rank("bao zzz", "Báo cáo 2026.md"), None);
        assert_eq!(rank("   ", "Files"), None);
    }
}
