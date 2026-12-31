//! Taking in a calendar file from elsewhere (an export, an invitation, an update or a cancellation).
//!
//! Events are matched by `UID` and `RECURRENCE-ID`. A stored event is replaced only by one that is not older:
//! a higher `SEQUENCE`, or the same `SEQUENCE` with a `DTSTAMP` that is not earlier. So the same file taken in
//! twice adds nothing, and an old invitation never undoes a newer change. The replacing event is kept as the
//! file has it, `ATTENDEE`, `ORGANIZER` and unknown lines included.

use crate::date::DateTime;
use crate::edit::{delete, is_series, on_clock, rezone, time_like, Scope};
use crate::event::{Calendar, Event, Time};
use crate::ical;
use crate::ical_value::{ieq, split, unescape};
use alloc::string::String;
use alloc::vec::Vec;

/// True for a file that takes events away (`METHOD:CANCEL`).
pub fn is_cancel(file: &Calendar) -> bool {
    file.prop("METHOD").is_some_and(|m| ieq(m.trim(), "CANCEL"))
}

/// The first of `calendars` that holds an event with this `UID`.
pub fn home(calendars: &[&Calendar], uid: &str) -> Option<usize> {
    if uid.is_empty() {
        return None;
    }
    calendars.iter().position(|c| c.events.iter().any(|e| e.uid == uid))
}

/// The events of a file, sorted by where they go.
pub struct Parts {
    /// Events whose `UID` is stored already: one entry for each calendar that holds some.
    pub known: Vec<(usize, Calendar)>,
    /// Events that are in no calendar yet: the user says which one gets them.
    pub new: Calendar,
}

/// Divides `file` among the calendars that hold its events. Every part has the file's zone names and kept
/// components.
pub fn split_up(calendars: &[&Calendar], mut file: Calendar) -> Parts {
    let events = core::mem::take(&mut file.events);
    let mut parts = Parts {
        known: Vec::new(),
        new: file.clone(),
    };
    for ev in events {
        let Some(at) = home(calendars, &ev.uid) else {
            parts.new.events.push(ev);
            continue;
        };
        match parts.known.iter_mut().find(|(i, _)| *i == at) {
            Some((_, part)) => part.events.push(ev),
            None => {
                let mut part = file.clone();
                part.events.push(ev);
                parts.known.push((at, part));
            }
        }
    }
    parts
}

/// What [`merge`] did with the events of a file.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct Merged {
    pub added: usize,
    pub updated: usize,
    /// Left out because the stored event is newer.
    pub older: usize,
}

/// True when `new` must not replace `old`.
fn stale(new: &Event, old: &Event) -> bool {
    match new.sequence().cmp(&old.sequence()) {
        core::cmp::Ordering::Less => true,
        core::cmp::Ordering::Greater => false,
        // a missing DTSTAMP says nothing about the age
        core::cmp::Ordering::Equal => {
            matches!((new.stamp, old.stamp), (Some(n), Some(o)) if n.at.to_secs() < o.at.to_secs())
        }
    }
}

/// True when the two events differ in nothing but their `DTSTAMP`.
fn same_content(a: &Event, b: &Event) -> bool {
    let mut b = b.clone();
    b.stamp = a.stamp;
    *a == b
}

/// Adds the events of `file` to `into`, or updates the ones that are there, by the rule of this module. An
/// event without a `UID` is added unless the same event is there. A replaced event keeps its reminders when
/// the new one brings none. The kept components of the file (time zone definitions ...) are added when `into`
/// does not have the same lines yet.
pub fn merge(into: &mut Calendar, mut file: Calendar) -> Merged {
    rezone(&mut file.events, &file.tzids, &mut into.tzids);
    let mut done = Merged::default();
    for mut ev in file.events {
        let rid = ev.more().recurrence_id;
        let found = into.events.iter().position(|e| {
            if ev.uid.is_empty() {
                same_content(e, &ev)
            } else {
                e.uid == ev.uid && e.more().recurrence_id == rid
            }
        });
        let Some(i) = found else {
            into.events.push(ev);
            done.added += 1;
            continue;
        };
        let old = &into.events[i];
        if stale(&ev, old) {
            done.older += 1;
            continue;
        }
        let silent = |e: &Event| e.more().alarms.is_empty() && !e.more().lines.iter().any(|l| ieq(l, "BEGIN:VALARM"));
        if silent(&ev) && !old.more().alarms.is_empty() {
            ev.more_mut().alarms = old.more().alarms.clone();
        }
        if *old != ev {
            into.events[i] = ev;
            done.updated += 1;
        }
    }
    // one kept component at a time: from a BEGIN at depth 0 to its END
    let (mut depth, mut from) = (0i32, 0);
    for (i, line) in file.other.iter().enumerate() {
        let upper = line.to_ascii_uppercase();
        if upper.starts_with("BEGIN:") {
            depth += 1;
        } else if upper.starts_with("END:") {
            depth -= 1;
            if depth <= 0 {
                let block = &file.other[from..=i];
                if !into.other.windows(block.len()).any(|w| w == block) {
                    into.other.extend_from_slice(block);
                }
                (depth, from) = (0, i + 1);
            }
        }
    }
    done
}

/// Takes out of `into` what the cancellation `file` names, and returns how many events or occurrences that
/// was. An event without a `RECURRENCE-ID` removes the whole series; one with it removes that occurrence.
/// A cancellation with a lower `SEQUENCE` than the stored event is ignored.
pub fn cancel(into: &mut Calendar, file: &Calendar, utc_offset: i32) -> usize {
    let mut gone = file.events.clone();
    let mut zones = into.tzids.clone();
    rezone(&mut gone, &file.tzids, &mut zones);
    let mut removed = 0;
    for c in gone.iter().filter(|c| !c.uid.is_empty()) {
        let sequence = c.sequence();
        let events = &mut into.events;
        let at = |events: &[Event], rid: Option<Time>| {
            events
                .iter()
                .position(|e| e.uid == c.uid && e.more().recurrence_id == rid)
        };
        let Some(rid) = c.more().recurrence_id else {
            let master = at(events, None).map(|i| events[i].sequence());
            if master.is_none_or(|s| s <= sequence) {
                let before = events.len();
                events.retain(|e| e.uid != c.uid || e.sequence() > sequence);
                removed += before - events.len();
            }
            continue;
        };
        if let Some(i) = at(events, Some(rid)) {
            if events[i].sequence() <= sequence {
                delete(events, i, 0, Scope::All, utc_offset);
                removed += 1;
            }
        } else if let Some(m) = events.iter().position(|e| e.uid == c.uid && is_series(e)) {
            let master = &mut events[m];
            if master.sequence() > sequence {
                continue;
            }
            let start = DateTime::from_secs(on_clock(&rid, master.start.zone, utc_offset));
            let date = time_like(&master.start, start.to_secs());
            if !master.more().exdates.contains(&date) {
                master.more_mut().exdates.push(date);
                removed += 1;
            }
        }
    }
    removed
}

/// What a new event can be filled with from a file: the fields of its first event.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Seed {
    pub summary: String,
    pub location: String,
    pub description: String,
    /// `None` when the file gives no usable `DTSTART`.
    pub start: Option<Time>,
    /// The end, from `DTEND` or `DURATION`; `None` when there is no start or neither of the two.
    pub end: Option<Time>,
}

/// Reads the fields of the first event of `data`, which may lack a `DTSTART` (it is then not an event of the
/// calendar, see [`Calendar::other`]).
pub fn seed(data: &[u8]) -> Result<Seed, ical::Error> {
    let file = ical::parse(data)?;
    if let Some(e) = file.events.first() {
        let end = e.end.or_else(|| {
            e.more().duration.map(|d| Time {
                at: DateTime::from_secs(e.start.at.to_secs() + d),
                zone: e.start.zone,
            })
        });
        return Ok(Seed {
            summary: e.summary.clone(),
            location: e.location.clone(),
            description: e.description.clone(),
            start: Some(e.start),
            end,
        });
    }
    let mut seed = Seed::default();
    let mut depth = 0;
    let lines = file.other.iter().skip_while(|l| !ieq(l, "BEGIN:VEVENT"));
    for line in lines {
        let Some(p) = split(line) else { continue };
        if ieq(p.name, "BEGIN") {
            depth += 1;
        } else if ieq(p.name, "END") {
            depth -= 1;
            if depth == 0 {
                break;
            }
        } else if depth == 1 {
            let field = [
                ("SUMMARY", &mut seed.summary),
                ("LOCATION", &mut seed.location),
                ("DESCRIPTION", &mut seed.description),
            ]
            .into_iter()
            .find(|(n, f)| ieq(n, p.name) && f.is_empty());
            if let Some((_, f)) = field {
                *f = unescape(p.value);
            }
        }
    }
    Ok(seed)
}
