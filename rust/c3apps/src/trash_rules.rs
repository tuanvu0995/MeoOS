//! What Files says and checks about the Trash, apart from the drawing (apps/explorer_trash.rs): pure
//! functions, tested on the host by `tools/test-trash.sh`.

use alloc::format;
use alloc::string::String;

const MONTHS: [&str; 12] = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];

/// The "Deleted" column, "24 Dec 13:02", from local time in seconds since 1970 (`trash::Item::deleted`).
/// Blank when the date is not known: no info file, or the clock was not set (written as 1970).
pub fn date(deleted: Option<u32>) -> String {
    let secs = match deleted {
        Some(s) if s >= 86_400 => s,
        _ => return String::new(),
    };
    // civil date from the day count (the year starts on 1 March, so the leap day is its last day)
    let z = u64::from(secs / 86_400) + 719_468;
    let doe = z % 146_097;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let day = doy - (153 * mp + 2) / 5 + 1;
    let month = if mp < 10 { mp + 2 } else { mp - 10 }; // 0 is January
    format!("{:02} {} {:02}:{:02}", day, MONTHS[month as usize], secs / 3600 % 24, secs / 60 % 60)
}

/// The "Original location" column: the folder the item was in.
pub fn location(original: Option<&str>) -> String {
    match original.and_then(|p| p.rfind('/').map(|i| (p, i))) {
        Some((_, 0)) => String::from("/"),
        Some((p, i)) => String::from(&p[..i]),
        None => String::from("Unknown"),
    }
}

/// Is the folder `dir` the item at `path`, or inside it? Such an item is not moved to the Trash from there.
pub fn holds(path: &str, dir: &str) -> bool {
    dir.strip_prefix(path).is_some_and(|rest| rest.is_empty() || rest.starts_with('/'))
}

/// The question of the dialog that deletes for good. `first` is the name of the first of `count` items.
pub fn delete_question(first: &str, count: usize) -> String {
    if count == 1 {
        format!("Delete {} permanently?", first)
    } else {
        format!("Delete {} items permanently?", count)
    }
}

/// The status line after an action on several items: what was done, and what was not with the first reason.
/// `done` is "Restored" or "Moved", `verb` "restore" or "move"; `to` is added to a success (" to Trash").
pub fn outcome(done: &str, verb: &str, to: &str, ok: usize, first_ok: &str, failed: usize, first_failed: &str) -> String {
    match (ok, failed) {
        (1, 0) => format!("{} {}{}", done, first_ok, to),
        (_, 0) => format!("{} {} items{}", done, ok, to),
        (_, 1) => format!("Cannot {} {}", verb, first_failed),
        _ => format!("Cannot {} {} items, the first: {}", verb, failed, first_failed),
    }
}
