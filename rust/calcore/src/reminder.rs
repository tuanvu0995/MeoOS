//! Reminders: which come next, and the names they have in the system's alarm table. This crate only computes
//! times; the app sets the alarms.

use crate::date::{Date, DateTime};
use crate::event::Event;
use crate::recur::{Series, HORIZON};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The next moment a reminder is due.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Reminder {
    /// When to show it: UTC seconds since 1970, the unit of the system clock.
    pub at: i64,
    /// Index of the event in the list that was searched.
    pub event: usize,
    /// Start of the occurrence it announces, in local seconds.
    pub start: i64,
}

/// The next reminders due after `after` (UTC seconds), the earliest first, `max` at most: what an alarm table
/// with `max` places should hold, so that reminders arrive while the app is closed. A repeating event gives
/// one entry per occurrence.
pub fn upcoming(events: &[Event], after: i64, utc_offset: i32, max: usize) -> Vec<Reminder> {
    let series = Series::new(events, utc_offset);
    let off = utc_offset as i64;
    let mut out: Vec<Reminder> = Vec::new();
    for (i, ev) in events.iter().enumerate() {
        for alarm in &ev.more().alarms {
            let trigger = alarm.trigger as i64;
            let mut taken = 0;
            // nothing later than the latest entry of a full list can get in
            let limit = if out.len() >= max {
                out.iter().map(|r| r.at).max().unwrap_or(i64::MAX)
            } else {
                i64::MAX
            };
            series.each(i, after + off - trigger + 1, HORIZON, &mut |o| {
                let at = o.start - off + trigger;
                if at > after && at <= limit {
                    out.push(Reminder {
                        at,
                        event: i,
                        start: o.start,
                    });
                    taken += 1;
                }
                taken < max && at <= limit
            });
        }
        if out.len() > 4 * max.max(1) {
            out.sort_unstable_by_key(|r| (r.at, r.event));
            out.truncate(max);
        }
    }
    out.sort_unstable_by_key(|r| (r.at, r.event));
    out.dedup();
    out.truncate(max);
    out
}

/// The name of a reminder in the system's alarm table: a hash of the event's `UID` and the local start of the
/// occurrence, `1a2b3c4d-2026-12-24-0930`. Lower-case letters, digits and `-` only, 24 characters.
pub fn alarm_key(uid: &str, start: i64) -> String {
    let t = DateTime::from_secs(start);
    format!(
        "{:08x}-{:04}-{:02}-{:02}-{:02}{:02}",
        uid_hash(uid),
        t.date.year,
        t.date.month,
        t.date.day,
        t.hour,
        t.minute
    )
}

/// The hash of a `UID` that [`alarm_key`] uses (FNV-1a, 32 bits).
pub fn uid_hash(uid: &str) -> u32 {
    uid.bytes()
        .fold(0x811c_9dc5u32, |h, b| (h ^ b as u32).wrapping_mul(0x0100_0193))
}

/// What a key of [`alarm_key`] names: the hash of the `UID` and the local start of the occurrence.
pub fn parse_alarm_key(key: &str) -> Option<(u32, i64)> {
    let b = key.as_bytes();
    if b.len() != 24 || !key.is_ascii() || [8, 13, 16, 19].iter().any(|&i| b[i] != b'-') {
        return None;
    }
    let num = |from: usize, to: usize| key[from..to].parse::<u16>().ok();
    let date = Date::new(num(9, 13)?, num(14, 16)? as u8, num(17, 19)? as u8)?;
    let at = DateTime::new(date, num(20, 22)? as u8, num(22, 24)? as u8, 0)?;
    Some((u32::from_str_radix(&key[..8], 16).ok()?, at.to_secs()))
}
