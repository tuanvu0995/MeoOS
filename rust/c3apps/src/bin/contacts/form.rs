//! What the edit view holds, and how it goes back into a card; birthdays as typed and as shown. Pure.

use vcard::{Card, Label, Typed, MAX_ENTRIES};
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

const MONTHS: [&str; 12] =
    ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];
/// What may follow the three letters when a month is typed in full.
const MONTH_ENDS: [&str; 12] = ["uary", "ruary", "ch", "il", "", "e", "y", "ust", "tember", "ober", "ember", "ember"];

/// A birthday as (year, month, day); the year may be left out. Reads `YYYYMMDD`, `YYYY-MM-DD`, `--MMDD` and
/// `--MM-DD`.
pub fn parse_birthday(text: &str) -> Option<(Option<u32>, u32, u32)> {
    let text = text.trim();
    let text = text.split('T').next()?;
    let (year, rest) = match text.strip_prefix("--") {
        Some(rest) => (None, rest),
        None => {
            let year = text.get(..4)?;
            if !year.bytes().all(|b| b.is_ascii_digit()) {
                return None;
            }
            (Some(year.parse().ok()?), text[4..].strip_prefix('-').unwrap_or(&text[4..]))
        }
    };
    let digits: String = match rest.len() {
        4 => rest.to_string(),
        5 if rest.as_bytes()[2] == b'-' => format!("{}{}", rest.get(..2)?, rest.get(3..)?),
        _ => return None,
    };
    if !digits.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    date(year, digits[..2].parse().ok()?, digits[2..].parse().ok()?)
}

/// The date, when there is such a day.
fn date(year: Option<u32>, month: u32, day: u32) -> Option<(Option<u32>, u32, u32)> {
    let leap = year.is_none_or(|y: u32| y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    let days = match month {
        2 => 28 + u32::from(leap),
        4 | 6 | 9 | 11 => 30,
        1..=12 => 31,
        _ => return None,
    };
    (1..=days).contains(&day).then_some((year, month, day))
}

/// A birthday as the user types it: `12 Apr 1991` or `12 Apr` (the month may be written in full), or one of the
/// forms of [`parse_birthday`].
fn parse_typed(text: &str) -> Option<(Option<u32>, u32, u32)> {
    let mut words = text.split_whitespace();
    let (Some(day), Some(month)) = (words.next(), words.next()) else { return parse_birthday(text) };
    let year = match words.next() {
        Some(y) if y.len() == 4 && y.bytes().all(|b| b.is_ascii_digit()) => Some(y.parse().ok()?),
        Some(_) => return None,
        None => None,
    };
    if words.next().is_some() || !day.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let month = month.to_ascii_lowercase();
    let at = (0..12).find(|&i| {
        month.strip_prefix(&MONTHS[i].to_ascii_lowercase()).is_some_and(|rest| MONTH_ENDS[i].starts_with(rest))
    })?;
    date(year, at as u32 + 1, day.parse().ok()?)
}

/// A birthday as the detail view shows it and the edit field holds it; a value it cannot read is shown as it is.
pub fn birthday_shown(text: &str) -> String {
    match parse_birthday(text) {
        Some((Some(y), m, d)) => format!("{d} {} {y}", MONTHS[m as usize - 1]),
        Some((None, m, d)) => format!("{d} {}", MONTHS[m as usize - 1]),
        None => text.to_string(),
    }
}

/// An email or phone row.
#[derive(Clone, PartialEq)]
pub struct Row {
    /// An index into [`Label::ALL`].
    pub label: usize,
    pub value: String,
    /// The entry of the card it came from, whose parameters it keeps.
    from: Option<usize>,
}

impl Row {
    pub fn empty(label: Label) -> Row {
        Row { label: Label::ALL.iter().position(|&l| l == label).unwrap_or(0), value: String::new(), from: None }
    }
}

#[derive(Clone, PartialEq, Default)]
pub struct Draft {
    pub first: String,
    pub last: String,
    pub company: String,
    pub emails: Vec<Row>,
    pub phones: Vec<Row>,
    pub address: String,
    pub birthday: String,
    pub note: String,
    /// The fields of which there is at most one are there or not.
    pub has_company: bool,
    pub has_address: bool,
    pub has_birthday: bool,
    pub has_note: bool,
}

fn rows(entries: &[Typed]) -> Vec<Row> {
    let row = |(i, e): (usize, &Typed)| Row { from: Some(i), value: e.value.clone(), ..Row::empty(e.label) };
    entries.iter().enumerate().map(row).collect()
}

fn entries(rows: &[Row], old: &[Typed]) -> Vec<Typed> {
    rows.iter()
        .filter(|r| !r.value.trim().is_empty())
        .take(MAX_ENTRIES)
        .map(|r| {
            let mut entry = r.from.and_then(|i| old.get(i)).cloned().unwrap_or_default();
            entry.label = Label::ALL.get(r.label).copied().unwrap_or_default();
            entry.value = r.value.trim().to_string();
            entry
        })
        .collect()
}

impl Draft {
    /// The form of a new contact: the fields most people have.
    pub fn new() -> Draft {
        Draft {
            has_company: true,
            emails: Vec::from([Row::empty(Label::Home)]),
            phones: Vec::from([Row::empty(Label::Mobile)]),
            ..Draft::default()
        }
    }

    pub fn of(card: &Card) -> Draft {
        Draft {
            first: card.first.clone(),
            last: card.last.clone(),
            company: card.company.clone(),
            emails: rows(&card.emails),
            phones: rows(&card.phones),
            address: card.address_line(),
            birthday: birthday_shown(&card.birthday),
            note: card.note.clone(),
            has_company: !card.company.is_empty(),
            has_address: !card.address_line().is_empty(),
            has_birthday: !card.birthday.is_empty(),
            has_note: !card.note.is_empty(),
        }
    }

    /// `card` with what the form says, or why it cannot be saved. What was not changed stays as it was read.
    pub fn apply(&self, card: &Card) -> Result<Card, &'static str> {
        let before = Draft::of(card);
        let mut out = card.clone();
        let (first, last) = (self.first.trim(), self.last.trim());
        if first != before.first || last != before.last {
            out.first = first.to_string();
            out.last = last.to_string();
            out.full.clear();
        }
        out.company = if self.has_company { self.company.trim().to_string() } else { String::new() };
        out.emails = entries(&self.emails, &card.emails);
        out.phones = entries(&self.phones, &card.phones);
        if !self.has_address {
            out.address = Default::default();
        } else if self.address != before.address {
            out.address = Default::default();
            out.address[2] = self.address.trim().to_string(); // the street part holds a typed address
        }
        if !self.has_birthday || self.birthday.trim().is_empty() {
            out.birthday.clear();
        } else if self.birthday != before.birthday {
            let (year, m, d) = parse_typed(&self.birthday).ok_or("Write it like 12 Apr 1991.")?;
            out.birthday = match year {
                Some(y) => format!("{y:04}{m:02}{d:02}"),
                None => format!("--{m:02}{d:02}"),
            };
            // a new value is a date, whatever the old one was
            out.birthday_head.params.clear();
        }
        out.note = if self.has_note { String::from(self.note.trim_end()) } else { String::new() };
        let empty = out.first.is_empty() && out.last.is_empty() && out.company.is_empty();
        if empty && out.emails.is_empty() && out.phones.is_empty() {
            return Err("Add a name, email or phone");
        }
        Ok(out)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn birthdays() {
        assert_eq!(birthday_shown("19900312"), "12 Mar 1990");
        assert_eq!(birthday_shown("--02-29"), "29 Feb");
        assert_eq!(parse_typed("12 Apr 1991"), Some((Some(1991), 4, 12)));
        assert_eq!(parse_typed("3 september"), Some((None, 9, 3)));
        assert_eq!(parse_typed("12 OCT 1991"), Some((Some(1991), 10, 12)));
        assert_eq!(parse_typed("1991-04-12"), Some((Some(1991), 4, 12)));
        assert_eq!(parse_typed("31 Apr 1991"), None);
        assert_eq!(parse_typed("12 Aprx 1991"), None);
        assert_eq!(parse_typed("12 Apr 91"), None);
        assert_eq!(parse_birthday("1990-02-29"), None);
        assert_eq!(parse_birthday("12/03/1990"), None);
        assert_eq!(parse_birthday("éééé"), None);
    }

    #[test]
    fn an_unchanged_form_keeps_the_card() {
        let mut card = Card { first: "A".into(), full: "Dr A".into(), birthday: "19900312".into(), ..Card::default() };
        card.address[3] = "Town".into();
        assert!(Draft::of(&card).apply(&card) == Ok(card));
    }

    #[test]
    fn an_empty_form_is_not_saved() {
        assert!(Draft::new().apply(&Card::default()).is_err());
    }
}
