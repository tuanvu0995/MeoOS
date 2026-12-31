//! The words and figures the app shows for dates, times, repeat rules and reminders, and the reading of what
//! the user types into a date or time field. Kept here, away from the drawing, so that it is tested on the host.

use crate::date::{Date, DateTime, Weekday};
use crate::event::{Freq, Rule};
use alloc::format;
use alloc::string::String;

pub const MONTHS: [&str; 12] = [
    "January",
    "February",
    "March",
    "April",
    "May",
    "June",
    "July",
    "August",
    "September",
    "October",
    "November",
    "December",
];
/// Monday first, as [`Weekday::index`] counts.
pub const WEEKDAYS: [&str; 7] = ["Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"];

/// "Dec": the first three letters of the month's name.
pub fn month_short(month: u8) -> &'static str {
    &MONTHS[(month.clamp(1, 12) - 1) as usize][..3]
}

/// "December 2026".
pub fn month_title(d: Date) -> String {
    format!("{} {}", MONTHS[(d.month.clamp(1, 12) - 1) as usize], d.year)
}

/// Monday first, in full.
pub const WEEKDAYS_FULL: [&str; 7] = [
    "Monday",
    "Tuesday",
    "Wednesday",
    "Thursday",
    "Friday",
    "Saturday",
    "Sunday",
];

fn month_name(month: u8) -> &'static str {
    MONTHS[(month.clamp(1, 12) - 1) as usize]
}

/// The week that starts on `monday`: "21 - 27 December 2026", "28 December - 3 January 2027".
pub fn week_title(monday: Date) -> String {
    let sunday = monday.add_days(6);
    if monday.month == sunday.month {
        format!(
            "{} - {} {} {}",
            monday.day,
            sunday.day,
            month_name(sunday.month),
            sunday.year
        )
    } else {
        format!(
            "{} {} - {} {} {}",
            monday.day,
            month_name(monday.month),
            sunday.day,
            month_name(sunday.month),
            sunday.year
        )
    }
}

/// "Thursday 24 December 2026".
pub fn day_title(d: Date) -> String {
    format!(
        "{} {} {} {}",
        WEEKDAYS_FULL[d.weekday().index() as usize],
        d.day,
        month_name(d.month),
        d.year
    )
}

/// "Thu 24 Dec".
pub fn day_short(d: Date) -> String {
    format!(
        "{} {} {}",
        WEEKDAYS[d.weekday().index() as usize],
        d.day,
        month_short(d.month)
    )
}

/// "Thu 24 Dec 2026".
pub fn day_line(d: Date) -> String {
    format!("{} {}", day_short(d), d.year)
}

/// "2026-12-24", the form of a date field.
pub fn date_field(d: Date) -> String {
    format!("{:04}-{:02}-{:02}", d.year, d.month, d.day)
}

/// "09:30", from seconds on any clock.
pub fn time_of(secs: i64) -> String {
    let t = DateTime::from_secs(secs);
    format!("{:02}:{:02}", t.hour, t.minute)
}

fn number(s: &str, digits: core::ops::RangeInclusive<usize>) -> Option<u16> {
    (digits.contains(&s.len()) && s.bytes().all(|b| b.is_ascii_digit()))
        .then(|| s.parse().ok())
        .flatten()
}

/// Reads a date field: `2026-12-24`, also `2026-1-5`. Only the years the app shows are accepted.
pub fn parse_date(text: &str) -> Option<Date> {
    let mut parts = text.trim().split('-');
    let (y, m, d) = (
        number(parts.next()?, 4..=4)?,
        number(parts.next()?, 1..=2)?,
        number(parts.next()?, 1..=2)?,
    );
    let in_view = (crate::date::VIEW_YEARS.0..=crate::date::VIEW_YEARS.1).contains(&y);
    (parts.next().is_none() && in_view)
        .then(|| Date::new(y, m as u8, d as u8))
        .flatten()
}

/// Reads a time field: `09:30`, `9:30`, `930`, `9`. Gives seconds after midnight.
pub fn parse_time(text: &str) -> Option<i64> {
    let text = text.trim();
    let (h, m) = match text.split_once([':', '.']) {
        Some((h, m)) => (number(h, 1..=2)?, number(m, 2..=2)?),
        None if text.len() >= 3 => (
            number(&text[..text.len() - 2], 1..=2)?,
            number(&text[text.len() - 2..], 2..=2)?,
        ),
        None => (number(text, 1..=2)?, 0),
    };
    (h < 24 && m < 60).then_some(h as i64 * 3600 + m as i64 * 60)
}

/// One line that says how an event repeats: "Every day", "Every 2 weeks on Mon, Wed", "Every month",
/// "Every year until 2030-12-31". A rule with parts this line cannot say ends in "(custom)".
pub fn repeat_line(rule: &Rule, start: Date) -> String {
    let unit = match rule.freq {
        Freq::Daily => "day",
        Freq::Weekly => "week",
        Freq::Monthly => "month",
        Freq::Yearly => "year",
    };
    let mut out = match rule.interval {
        1 => format!("Every {unit}"),
        n => format!("Every {n} {unit}s"),
    };
    let own_day = rule.by_day.len() == 1 && rule.by_day[0] == (0, start.weekday());
    let plain_days = rule.by_day.iter().all(|(ord, _)| *ord == 0);
    let mut custom = !rule.by_month_day.is_empty() || !rule.by_month.is_empty() || rule.week_start != Weekday::Mon;
    if rule.freq == Freq::Weekly && plain_days {
        if !rule.by_day.is_empty() && !own_day {
            let mut days: alloc::vec::Vec<Weekday> = rule.by_day.iter().map(|(_, d)| *d).collect();
            days.sort();
            days.dedup();
            let names: alloc::vec::Vec<&str> = days.iter().map(|d| WEEKDAYS[d.index() as usize]).collect();
            out += &format!(" on {}", names.join(", "));
        }
    } else if !rule.by_day.is_empty() {
        custom = true;
    }
    if let Some(n) = rule.count {
        out += &format!(", {n} times");
    }
    if let Some(u) = &rule.until {
        let d = u.at.date;
        out += &format!(" until {} {} {}", d.day, month_short(d.month), d.year);
    }
    if custom {
        out += " (custom)";
    }
    out
}

/// The reminder choices of the editor: seconds before the start, and the label of each.
pub const REMINDERS: [(i32, &str); 6] = [
    (0, "At start"),
    (300, "5 minutes before"),
    (600, "10 minutes before"),
    (1800, "30 minutes before"),
    (3600, "1 hour before"),
    (86_400, "1 day before"),
];

/// What a reminder `trigger` seconds from the start is called (negative is before).
pub fn reminder_line(trigger: i32) -> String {
    if let Some((_, label)) = REMINDERS.iter().find(|(s, _)| -*s == trigger) {
        return (*label).into();
    }
    let (n, word) = (trigger.unsigned_abs(), if trigger < 0 { "before" } else { "after" });
    match n {
        n if n % 86_400 == 0 => format!("{} days {word}", n / 86_400),
        n if n % 3600 == 0 => format!("{} hours {word}", n / 3600),
        n => format!("{} minutes {word}", n / 60),
    }
}
