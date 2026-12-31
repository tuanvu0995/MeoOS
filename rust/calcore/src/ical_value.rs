//! The pieces of an iCalendar content line and the values the reader interprets: dates and times, durations,
//! repeat rules, escaped text. Every function returns `None` for a value it does not understand; the reader
//! then keeps the line as text.

use crate::date::{Date, DateTime, Weekday};
use crate::event::{Freq, Rule, Time, Zone};
use alloc::string::String;
use alloc::vec::Vec;

/// Most entries in one `BYDAY`, `BYMONTHDAY` or `BYMONTH` list; a longer list makes the rule unsupported.
const MAX_RULE_LIST: usize = 64;
/// Most distinct time-zone names per file; a time in a further zone is kept as text.
const MAX_TZIDS: usize = 256;

/// A content line in its three parts; `params` is empty or starts with `;`.
pub(crate) struct Prop<'a> {
    pub name: &'a str,
    pub params: &'a str,
    pub value: &'a str,
}

pub(crate) fn split(line: &str) -> Option<Prop<'_>> {
    let (mut quoted, mut name_end) = (false, None);
    for (i, c) in line.bytes().enumerate() {
        match c {
            b'"' => quoted = !quoted,
            b';' if !quoted && name_end.is_none() => name_end = Some(i),
            b':' if !quoted => {
                let n = name_end.unwrap_or(i);
                return Some(Prop {
                    name: &line[..n],
                    params: &line[n..i],
                    value: &line[i + 1..],
                });
            }
            _ => {}
        }
    }
    None
}

/// The pieces of `s` between `sep` characters that are outside double quotes.
pub(crate) fn split_unquoted(s: &str, sep: u8) -> impl Iterator<Item = &str> {
    let (mut quoted, mut start, mut done) = (false, 0, false);
    core::iter::from_fn(move || {
        if done {
            return None;
        }
        for (i, c) in s.bytes().enumerate().skip(start) {
            if c == b'"' {
                quoted = !quoted;
            } else if c == sep && !quoted {
                let piece = &s[start..i];
                start = i + 1;
                return Some(piece);
            }
        }
        done = true;
        Some(&s[start..])
    })
}

/// The parameters of a date or date-time property: the interpreted ones, and the others as text.
pub(crate) struct TimeParams<'a> {
    pub tzid: Option<&'a str>,
    pub rest: String,
}

pub(crate) fn time_params(params: &str) -> TimeParams<'_> {
    let mut out = TimeParams {
        tzid: None,
        rest: String::new(),
    };
    for seg in split_unquoted(params.get(1..).unwrap_or(""), b';').filter(|s| !s.is_empty()) {
        match seg.split_once('=') {
            Some((k, v)) if k.eq_ignore_ascii_case("TZID") => out.tzid = Some(v.trim_matches('"')),
            // the value itself says whether it is a date or a date-time
            Some((k, v)) if k.eq_ignore_ascii_case("VALUE") && (ieq(v, "DATE") || ieq(v, "DATE-TIME")) => {}
            _ => {
                out.rest.push(';');
                out.rest.push_str(seg);
            }
        }
    }
    out
}

pub(crate) fn ieq(a: &str, b: &str) -> bool {
    a.eq_ignore_ascii_case(b)
}

/// `n` decimal digits at `at`.
fn digits(b: &[u8], at: usize, n: usize) -> Option<u32> {
    let part = b.get(at..at + n)?;
    part.iter()
        .try_fold(0u32, |acc, c| c.is_ascii_digit().then(|| acc * 10 + (c - b'0') as u32))
}

/// `YYYYMMDD` or `YYYYMMDDTHHMMSS[Z]`: a [`Zone::Date`], [`Zone::Floating`] or [`Zone::Utc`] time.
fn parse_time(value: &str) -> Option<Time> {
    let b = value.trim().as_bytes();
    let date = Date::new(digits(b, 0, 4)? as u16, digits(b, 4, 2)? as u8, digits(b, 6, 2)? as u8)?;
    if b.len() == 8 {
        return Some(Time::date(date));
    }
    if b.get(8) != Some(&b'T') {
        return None;
    }
    let at = DateTime::new(
        date,
        digits(b, 9, 2)? as u8,
        digits(b, 11, 2)? as u8,
        digits(b, 13, 2)? as u8,
    )?;
    match &b[15..] {
        b"" => Some(Time::floating(at)),
        b"Z" | b"z" => Some(Time::utc(at)),
        _ => None,
    }
}

/// A property value with its `TZID` parameter; the zone name is added to `tzids`.
pub(crate) fn parse_zoned(value: &str, tzid: Option<&str>, tzids: &mut Vec<String>) -> Option<Time> {
    let mut t = parse_time(value)?;
    if let (Zone::Floating, Some(name)) = (t.zone, tzid) {
        let i = match tzids.iter().position(|z| z == name) {
            Some(i) => i,
            None if tzids.len() < MAX_TZIDS => {
                tzids.push(name.into());
                tzids.len() - 1
            }
            None => return None,
        };
        t.zone = Zone::Tzid(i as u16);
    }
    Some(t)
}

/// A duration such as `-PT15M`, `P1D`, `P1W`, `PT1H30M`, in seconds.
pub(crate) fn parse_duration(value: &str) -> Option<i64> {
    let s = value.trim();
    let (neg, s) = match s.as_bytes().first()? {
        b'-' => (true, &s[1..]),
        b'+' => (false, &s[1..]),
        _ => (false, s),
    };
    let s = s.strip_prefix(['P', 'p'])?;
    let (mut total, mut n, mut have_n, mut in_time, mut parts) = (0i64, 0i64, false, false, 0);
    for c in s.bytes() {
        let unit = match c.to_ascii_uppercase() {
            b'0'..=b'9' => {
                n = n.checked_mul(10)?.checked_add((c - b'0') as i64)?;
                have_n = true;
                continue;
            }
            b'T' if !in_time && !have_n => {
                in_time = true;
                continue;
            }
            b'W' if !in_time => 7 * 86_400,
            b'D' if !in_time => 86_400,
            b'H' if in_time => 3600,
            b'M' if in_time => 60,
            b'S' if in_time => 1,
            _ => return None,
        };
        if !have_n {
            return None;
        }
        total = total.checked_add(n.checked_mul(unit)?)?;
        (n, have_n, parts) = (0, false, parts + 1);
    }
    (parts > 0 && !have_n).then_some(if neg { -total } else { total })
}

fn parse_weekday(s: &str) -> Option<Weekday> {
    const NAMES: [&str; 7] = ["MO", "TU", "WE", "TH", "FR", "SA", "SU"];
    NAMES
        .iter()
        .position(|n| ieq(n, s))
        .map(|i| Weekday::from_index(i as u8))
}

/// A comma-separated list of numbers, each accepted by `ok`.
fn parse_list<T: TryFrom<i32>>(value: &str, ok: impl Fn(i32) -> bool) -> Option<Vec<T>> {
    let mut out = Vec::new();
    for item in value.split(',') {
        let n: i32 = item.trim().parse().ok()?;
        if !ok(n) || out.len() >= MAX_RULE_LIST {
            return None;
        }
        out.push(T::try_from(n).ok()?);
    }
    Some(out)
}

/// An `RRULE` value; `None` when it has a part outside the supported subset or is malformed.
pub(crate) fn parse_rule(value: &str) -> Option<Rule> {
    let mut rule = Rule::every(Freq::Daily);
    let mut have_freq = false;
    for part in value.trim().split(';').filter(|p| !p.is_empty()) {
        let (key, v) = part.split_once('=')?;
        match key.to_ascii_uppercase().as_str() {
            "FREQ" => {
                rule.freq = match v.to_ascii_uppercase().as_str() {
                    "DAILY" => Freq::Daily,
                    "WEEKLY" => Freq::Weekly,
                    "MONTHLY" => Freq::Monthly,
                    "YEARLY" => Freq::Yearly,
                    _ => return None,
                };
                have_freq = true;
            }
            "INTERVAL" => rule.interval = v.parse().ok().filter(|&n| n >= 1)?,
            "COUNT" => rule.count = Some(v.parse().ok().filter(|&n| n >= 1)?),
            "UNTIL" => rule.until = Some(parse_time(v)?),
            "WKST" => rule.week_start = parse_weekday(v)?,
            "BYMONTH" => rule.by_month = parse_list(v, |n| (1..=12).contains(&n))?,
            "BYMONTHDAY" => rule.by_month_day = parse_list(v, |n| n != 0 && (-31..=31).contains(&n))?,
            "BYDAY" => {
                for item in v.split(',') {
                    let item = item.trim();
                    let at = item.len().checked_sub(2).filter(|&i| item.is_char_boundary(i))?;
                    let ord: i8 = if at == 0 {
                        0
                    } else {
                        item[..at].parse().ok().filter(|n| *n != 0)?
                    };
                    if !(-53..=53).contains(&ord) || rule.by_day.len() >= MAX_RULE_LIST {
                        return None;
                    }
                    rule.by_day.push((ord, parse_weekday(&item[at..])?));
                }
            }
            _ => return None,
        }
    }
    have_freq.then_some(rule)
}

/// Removes the escapes of a TEXT value: `\n`, `\,`, `\;`, `\\`.
pub(crate) fn unescape(value: &str) -> String {
    let mut out = String::with_capacity(value.len());
    let mut chars = value.chars();
    while let Some(c) = chars.next() {
        if c != '\\' {
            out.push(c);
            continue;
        }
        match chars.next() {
            Some('n') | Some('N') => out.push('\n'),
            Some(other) => out.push(other),
            None => out.push('\\'),
        }
    }
    out
}
