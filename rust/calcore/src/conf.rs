//! The app's settings file `calendar.conf`: which calendars exist, their names, colours and whether they are
//! shown, and the view that was open. One `key = value` per line; unknown lines are ignored, and a missing or
//! damaged file gives the default calendars.
//!
//! ```text
//! view = month
//! calendar = personal.ics, blue, shown, Personal
//! calendar = work.ics, teal, hidden, Work
//! last = work.ics
//! ```

use crate::MAX_CALENDARS;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The colours a calendar can have, by their names in the file. The index is what [`Entry::color`] holds; the
/// app maps it to the theme's accent fills.
pub const COLORS: [&str; 6] = ["blue", "teal", "yellow", "green", "red", "pink"];

/// Which view the window shows.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum View {
    Day,
    Week,
    #[default]
    Month,
}

const VIEWS: [(&str, View); 3] = [("day", View::Day), ("week", View::Week), ("month", View::Month)];

/// One calendar of the list.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Entry {
    /// File name inside the `calendars` folder: lower-case letters, digits and `-`, ending in `.ics`.
    pub file: String,
    /// Index into [`COLORS`].
    pub color: u8,
    pub shown: bool,
    /// The name the user sees.
    pub name: String,
}

#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Conf {
    pub view: View,
    pub calendars: Vec<Entry>,
    /// File name of the calendar an event was last put into; empty before the first one.
    pub last: String,
}

/// True for a name that can only be a file directly inside the calendars folder.
pub fn valid_file(name: &str) -> bool {
    let stem = name.strip_suffix(".ics").unwrap_or("");
    (1..=40).contains(&stem.len())
        && stem
            .bytes()
            .all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'-')
}

/// A file name for a new calendar called `name` that none of `taken` has: `work.ics`, `work-2.ics` ...
pub fn file_for(name: &str, taken: &[Entry]) -> String {
    let mut stem: String = name
        .chars()
        .map(|c| c.to_ascii_lowercase())
        .map(|c| {
            if c.is_ascii_lowercase() || c.is_ascii_digit() {
                c
            } else {
                '-'
            }
        })
        .collect();
    stem.truncate(32);
    let stem = stem.trim_matches('-');
    let stem = if stem.is_empty() { "calendar" } else { stem };
    let mut file = format!("{stem}.ics");
    let mut n = 2;
    while taken.iter().any(|e| e.file == file) {
        file = format!("{stem}-{n}.ics");
        n += 1;
    }
    file
}

/// The calendars of a first start.
pub fn defaults() -> Conf {
    let entry = |name: &str, color: u8| Entry {
        file: file_for(name, &[]),
        color,
        shown: true,
        name: name.into(),
    };
    Conf {
        view: View::Month,
        calendars: [("Personal", 0), ("Work", 1), ("Family", 2), ("Holidays", 3)]
            .map(|(n, c)| entry(n, c))
            .into(),
        last: String::new(),
    }
}

/// Reads the file. Lines that make no sense are skipped; at most [`MAX_CALENDARS`] calendars are kept, and a
/// file without any gives the defaults.
pub fn parse(text: &str) -> Conf {
    let mut conf = Conf::default();
    for line in text.lines() {
        let Some((key, value)) = line.split_once('=') else {
            continue;
        };
        let value = value.trim();
        match key.trim() {
            "view" => conf.view = VIEWS.iter().find(|(n, _)| *n == value).map_or(conf.view, |(_, v)| *v),
            "last" if valid_file(value) => conf.last = value.into(),
            "calendar" => {
                let mut parts = value.splitn(4, ',').map(str::trim);
                let (Some(file), Some(color), Some(shown), Some(name)) =
                    (parts.next(), parts.next(), parts.next(), parts.next())
                else {
                    continue;
                };
                let color = COLORS.iter().position(|c| *c == color).unwrap_or(0) as u8;
                let fresh = !conf.calendars.iter().any(|e| e.file == file);
                if valid_file(file) && fresh && !name.is_empty() && conf.calendars.len() < MAX_CALENDARS {
                    conf.calendars.push(Entry {
                        file: file.into(),
                        color,
                        shown: shown != "hidden",
                        name: name.into(),
                    });
                }
            }
            _ => {}
        }
    }
    if conf.calendars.is_empty() {
        conf.calendars = defaults().calendars;
    }
    conf
}

/// The text of the file.
pub fn format(conf: &Conf) -> String {
    let view = VIEWS.iter().find(|(_, v)| *v == conf.view).map_or("month", |(n, _)| n);
    let mut out = format!("view = {view}\n");
    for e in &conf.calendars {
        let color = COLORS[e.color as usize % COLORS.len()];
        let shown = if e.shown { "shown" } else { "hidden" };
        // a line break in a name would start a new line of the file
        let name: String = e.name.chars().filter(|c| !c.is_control()).collect();
        out += &format!("calendar = {}, {color}, {shown}, {name}\n", e.file);
    }
    if valid_file(&conf.last) {
        out += &format!("last = {}\n", conf.last);
    }
    out
}
