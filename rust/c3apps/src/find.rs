//! Find and replace in a text, as pure rules (host test: tools/test_find.rs): plain words, no patterns. A search
//! reads the text where it is and builds no changed copy of it, so that it also works on a large file.

use alloc::string::String;

/// What is searched for.
pub struct Query {
    text: String,
    /// Upper and lower case are different letters.
    match_case: bool,
    /// Only where no letter, digit or "_" touches the match.
    whole_word: bool,
}

fn is_word(c: char) -> bool {
    c.is_alphanumeric() || c == '_'
}

/// Are these the same letter, case aside?
fn same(a: char, b: char) -> bool {
    a == b || if a.is_ascii() && b.is_ascii() { a.eq_ignore_ascii_case(&b) } else { a.to_lowercase().eq(b.to_lowercase()) }
}

impl Query {
    /// `None` for an empty text: it is found nowhere.
    pub fn new(text: &str, match_case: bool, whole_word: bool) -> Option<Query> {
        (!text.is_empty()).then(|| Query { text: String::from(text), match_case, whole_word })
    }

    /// Where a match that begins at `at` ends.
    fn end_at(&self, hay: &str, at: usize) -> Option<usize> {
        let end = if self.match_case {
            hay[at..].starts_with(self.text.as_str()).then(|| at + self.text.len())?
        } else {
            let mut chars = hay[at..].chars();
            let mut end = at;
            for want in self.text.chars() {
                let got = chars.next().filter(|&c| same(c, want))?;
                end += got.len_utf8();
            }
            end
        };
        let alone = !self.whole_word
            || (!hay[..at].chars().next_back().is_some_and(is_word) && !hay[end..].chars().next().is_some_and(is_word));
        alone.then_some(end)
    }

    /// The first match that begins at `from` or later, as the bytes `start..end`.
    pub fn next(&self, hay: &str, from: usize) -> Option<(usize, usize)> {
        let from = from.min(hay.len());
        if self.match_case {
            let mut at = from;
            loop {
                let start = at + hay[at..].find(self.text.as_str())?;
                if let Some(end) = self.end_at(hay, start) {
                    return Some((start, end));
                }
                at = start + hay[start..].chars().next()?.len_utf8();
            }
        }
        let first = self.text.chars().next()?;
        hay[from..]
            .char_indices()
            .filter(|&(_, c)| same(c, first))
            .find_map(|(i, _)| self.end_at(hay, from + i).map(|end| (from + i, end)))
    }

    /// The last match that begins before `before`.
    pub fn previous(&self, hay: &str, before: usize) -> Option<(usize, usize)> {
        let first = self.text.chars().next()?;
        hay[..before.min(hay.len())]
            .char_indices()
            .rev()
            .filter(|&(_, c)| if self.match_case { c == first } else { same(c, first) })
            .find_map(|(i, _)| self.end_at(hay, i).map(|end| (i, end)))
    }

    /// Is `a..b` a match? What Replace asks before it changes the selection.
    pub fn is_match(&self, hay: &str, a: usize, b: usize) -> bool {
        a <= b && b <= hay.len() && hay.is_char_boundary(a) && self.end_at(hay, a) == Some(b)
    }

    /// Every match replaced by `with`, as one change: the bytes `start..end` of the text become the returned
    /// text, and so many matches are in it. Matches do not overlap, and what was put in is not searched again.
    /// `None`: there is no match, or no memory for the result.
    pub fn replace_all(&self, hay: &str, with: &str) -> Option<(usize, usize, String, usize)> {
        let mut found: Option<(usize, usize)> = self.next(hay, 0);
        let start = found?.0;
        let (mut out, mut count, mut end) = (String::new(), 0, start);
        while let Some((a, b)) = found {
            let kept = &hay[end..a];
            out.try_reserve(kept.len() + with.len()).ok()?;
            out.push_str(kept);
            out.push_str(with);
            (end, count) = (b, count + 1);
            found = self.next(hay, b);
        }
        Some((start, end, out, count))
    }

    /// Which match of `hay` begins at `at` (counted from 1, 0 if none does) and how many there are, none
    /// overlapping another, counted up to `limit`.
    pub fn tally(&self, hay: &str, at: usize, limit: usize) -> (usize, usize) {
        let (mut from, mut total, mut index) = (0, 0, 0);
        while total < limit {
            let Some((start, end)) = self.next(hay, from) else { break };
            total += 1;
            if start == at {
                index = total;
            }
            from = end;
        }
        (index, total)
    }
}
