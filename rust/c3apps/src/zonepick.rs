//! The data side of choosing a time zone by its city (System Settings, Date & Time): the rows of the list,
//! the offset in force, which city the settings name, and what to store. Pure: the caller brings the zone
//! table (`crate::tz`, the one table of the system) and the settings. Host test: `tools/zonepick-test.sh`.
//!
//! Two settings are involved. `time.zone` is what the system goes by: a zone name, or a fixed offset left
//! from before ("+07:00"). `time.city` only remembers which of the cities of that zone was chosen.

use crate::tz::{City, Table};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// "UTC+7", "UTC-3:30", "UTC+0"
pub fn offset_label(utoff: i32) -> String {
    let sign = if utoff < 0 { '-' } else { '+' };
    let minutes = utoff.unsigned_abs() / 60;
    match (minutes / 60, minutes % 60) {
        (h, 0) => format!("UTC{}{}", sign, h),
        (h, m) => format!("UTC{}{}:{:02}", sign, h, m),
    }
}

/// The offset of a named zone at that instant as "+HH:MM", for code that reads offsets ("trash-clean").
/// `None` if the table has no zone of that name (a fixed offset, say, which needs no table).
pub fn offset_text(table: &Table, zone: &str, now: u32) -> Option<String> {
    let utoff = table.utc_to_local(table.find_zone(zone)?, now)?.utoff;
    let minutes = utoff.unsigned_abs() / 60;
    Some(format!("{}{:02}:{:02}", if utoff < 0 { '-' } else { '+' }, minutes / 60, minutes % 60))
}

/// One row of the list.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Row<'a> {
    pub city: &'a str,
    pub country: &'a str,
    /// The zone's name: what `time.zone` gets. Not shown.
    pub zone: &'a str,
    /// The offset in force at the instant asked about, daylight saving included.
    pub offset: String,
}

fn row<'a>(table: &Table<'a>, city: City<'a>, now: u32) -> Option<Row<'a>> {
    let local = table.utc_to_local(city.zone, now)?;
    Some(Row { city: city.name, country: city.country, zone: table.zone_name(city.zone)?, offset: offset_label(local.utoff) })
}

/// The rows that match what was typed (all of them for an empty query), sorted by city.
pub fn rows<'a>(table: &Table<'a>, query: &str, now: u32) -> Vec<Row<'a>> {
    table.find_cities(query.trim()).filter_map(|c| row(table, c, now)).collect()
}

/// The city the settings stand for: the remembered one if it is of that zone, else the first city of the zone.
/// `None` for a fixed offset and for a zone that no city of the list is in.
pub fn current<'a>(table: &Table<'a>, zone: &str, city: &str) -> Option<City<'a>> {
    let id = table.find_zone(zone)?;
    let of_zone = |c: &City| c.zone == id;
    (0..table.city_count())
        .filter_map(|i| table.city(i))
        .find(|c| of_zone(c) && c.name == city)
        .or_else(|| (0..table.city_count()).filter_map(|i| table.city(i)).find(of_zone))
}

/// Where the current city is among the rows.
pub fn position(rows: &[Row], current: Option<City>) -> Option<usize> {
    let c = current?;
    rows.iter().position(|r| r.city == c.name && r.country == c.country)
}

/// "+07:00", "-0330", "+7", "UTC": the seconds east of UTC, as the kernel reads them (kernel/clock.c).
fn fixed_offset(text: &str) -> i32 {
    let t = text.trim();
    let t = t.strip_prefix("UTC").or_else(|| t.strip_prefix("GMT")).unwrap_or(t);
    let (sign, rest) = match t.as_bytes().first() {
        Some(b'+') => (1, &t[1..]),
        Some(b'-') => (-1, &t[1..]),
        _ => return 0,
    };
    let (h, m) = match rest.split_once(':') {
        Some((h, m)) => (h, m),
        None if rest.len() > 2 => rest.split_at(rest.len() - 2),
        None => (rest, "0"),
    };
    match (h.parse::<i32>(), m.parse::<i32>()) {
        (Ok(h), Ok(m)) if m < 60 && h * 3600 + m * 60 <= 14 * 3600 => sign * (h * 3600 + m * 60),
        _ => 0,
    }
}

/// The system zone's offset from UTC at `now`, in seconds: of a named zone, else of a fixed offset. A zone
/// name without a table to look it up in gives 0.
pub fn utc_offset(table: Option<&Table>, zone: &str, now: u32) -> i32 {
    match table.and_then(|t| Some((t, t.find_zone(zone)?))) {
        Some((t, id)) => t.utc_to_local(id, now).map(|l| l.utoff).unwrap_or(0),
        None => fixed_offset(zone),
    }
}

/// What the "Time zone" row of the page shows: the city, or the offset when the settings name no city.
pub fn row_label(table: &Table, zone: &str, city: &str, now: u32) -> String {
    if let Some(c) = current(table, zone, city) {
        return String::from(c.name);
    }
    offset_label(utc_offset(Some(table), zone, now))
}
