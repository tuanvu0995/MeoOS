//! Changing a calendar: deleting and editing an event or part of a repeating one (adding the events of a
//! file is [`crate::import`]). A change to a repeating event has a [`Scope`]: only the chosen occurrence, that one and all
//! later ones, or the whole series.
//!
//! How each scope is stored, so that other programs read the same thing:
//! * one occurrence deleted: an `EXDATE` on the series;
//! * one occurrence changed: a second event with the same `UID` and a `RECURRENCE-ID`;
//! * this and later: the series ends before the occurrence (`UNTIL`, or a smaller `COUNT`), and for a change a
//!   new series with a new `UID` starts there.

use crate::date::{DateTime, DAY};
use crate::event::{Alarm, Calendar, Event, Rule, Time, Zone};
use crate::recur::instances;
use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;

/// How much of a repeating event a change applies to.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Scope {
    One,
    Following,
    All,
}

/// What the editor hands back: every field it shows.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Draft {
    pub summary: String,
    pub location: String,
    pub description: String,
    pub start: Time,
    /// For a whole-day event the day after its last day.
    pub end: Time,
    pub rule: Option<Rule>,
    /// Seconds from the start of the first reminder (negative is before); `None` removes the reminders.
    pub reminder: Option<i32>,
}

/// True for an event that repeats and is not itself a replaced occurrence: a change to it needs a [`Scope`].
pub fn is_series(ev: &Event) -> bool {
    ev.rule.is_some() && ev.more().recurrence_id.is_none()
}

/// `secs` on the clock of `like`, as a time of the same kind.
pub(crate) fn time_like(like: &Time, secs: i64) -> Time {
    let at = DateTime::from_secs(secs);
    match like.zone {
        Zone::Date => Time::date(at.date),
        zone => Time { at, zone },
    }
}

/// The seconds of `mark` on the clock of a series that starts in zone `own`.
pub(crate) fn on_clock(mark: &Time, own: Zone, utc_offset: i32) -> i64 {
    let shift = match (mark.zone == Zone::Utc, own == Zone::Utc) {
        (true, false) => utc_offset as i64,
        (false, true) => -(utc_offset as i64),
        _ => 0,
    };
    mark.at.to_secs() + shift
}

/// The replaced occurrences of the series `uid`: indexes of the events with that `UID` and a `RECURRENCE-ID`.
fn overrides<'a>(events: &'a [Event], uid: &'a str) -> impl Iterator<Item = usize> + 'a {
    (0..events.len())
        .filter(move |&i| !uid.is_empty() && events[i].uid == uid && events[i].more().recurrence_id.is_some())
}

/// Ends the series `index` before the occurrence that starts at `original` (on its own clock) and returns
/// how many occurrences a `COUNT` rule has left for what comes after. Removed dates from there on are dropped.
fn truncate(events: &mut [Event], index: usize, original: i64, utc_offset: i32) -> Option<u32> {
    let ev = &mut events[index];
    let (start, own) = (ev.start.at.to_secs(), ev.start.zone);
    let mut rest = None;
    if let Some(rule) = ev.rule.as_deref_mut() {
        if let Some(count) = rule.count {
            let mut before = 0u32;
            instances(start, rule, None, i64::MIN, original, &mut |_| {
                before += 1;
                true
            });
            rule.count = Some(before.max(1));
            rest = Some(count.saturating_sub(before).max(1));
        } else {
            // the last moment an occurrence may start: in UTC unless the series is written in plain local time
            rule.until = Some(match own {
                Zone::Date => Time::date(DateTime::from_secs(original - DAY).date),
                Zone::Floating => Time::floating(DateTime::from_secs(original - 1)),
                Zone::Utc => Time::utc(DateTime::from_secs(original - 1)),
                Zone::Tzid(_) => Time::utc(DateTime::from_secs(original - 1 - utc_offset as i64)),
            });
        }
    }
    if let Some(more) = ev.more.as_deref_mut() {
        more.exdates.retain(|x| on_clock(x, own, utc_offset) < original);
    }
    rest
}

/// Deletes event `index`, or the part of a repeating event that `scope` names, counted from the occurrence
/// that starts at `original` on the event's own clock ([`crate::recur::Occurrence::original`]).
pub fn delete(events: &mut Vec<Event>, index: usize, original: i64, scope: Scope, utc_offset: i32) {
    let Some(ev) = events.get(index) else { return };
    let (uid, own, start) = (ev.uid.clone(), ev.start.zone, ev.start.at.to_secs());
    if let Some(rid) = ev.more().recurrence_id {
        // a replaced occurrence: remove it, and remove its date from the series it belongs to
        events.remove(index);
        if let Some(master) = events
            .iter_mut()
            .find(|e| !uid.is_empty() && e.uid == uid && is_series(e))
        {
            master.more_mut().exdates.push(rid);
        }
        return;
    }
    let scope = match scope {
        _ if !is_series(ev) => Scope::All,
        Scope::Following if original <= start => Scope::All,
        s => s,
    };
    match scope {
        Scope::One => {
            let gone = time_like(&events[index].start, original);
            events[index].more_mut().exdates.push(gone);
        }
        Scope::Following => {
            truncate(events, index, original, utc_offset);
            let later: Vec<usize> = overrides(events, &uid)
                .filter(|&i| {
                    events[i]
                        .more()
                        .recurrence_id
                        .is_some_and(|r| on_clock(&r, own, utc_offset) >= original)
                })
                .collect();
            later.into_iter().rev().for_each(|i| drop(events.remove(i)));
        }
        Scope::All => {
            let mut i = 0;
            events.retain(|e| {
                i += 1;
                i - 1 != index && (uid.is_empty() || e.uid != uid || e.more().recurrence_id.is_none())
            });
        }
    }
}

/// Writes the editor's fields into an event. The time zone kind of the draft's times is kept as the editor
/// made it; lines the editor does not show stay as they are.
fn fill(ev: &mut Event, draft: &Draft, stamp: Option<Time>) {
    ev.summary = draft.summary.clone();
    ev.location = draft.location.clone();
    ev.description = draft.description.clone();
    ev.start = draft.start;
    ev.end = Some(draft.end);
    if stamp.is_some() {
        ev.stamp = stamp;
    }
    if ev.more.is_some() || draft.reminder.is_some() {
        let more = ev.more_mut();
        more.duration = None;
        match (draft.reminder, more.alarms.first_mut()) {
            (Some(trigger), Some(first)) => first.trigger = trigger,
            (Some(trigger), None) => more.alarms.push(Alarm {
                trigger,
                ..Default::default()
            }),
            (None, _) => more.alarms.clear(),
        }
    }
}

/// Moves the removed dates and the replaced occurrences of series `index` by `delta` seconds, after its start
/// moved by that much, and makes them the kind of time the new start is.
fn shift(events: &mut [Event], index: usize, delta: i64, utc_offset: i32, old_zone: Zone) {
    let start = events[index].start;
    let uid = events[index].uid.clone();
    let moved = |t: &Time| time_like(&start, on_clock(t, old_zone, utc_offset) + delta);
    if let Some(more) = events[index].more.as_deref_mut() {
        more.exdates.iter_mut().for_each(|x| *x = moved(x));
    }
    let others: Vec<usize> = overrides(events, &uid).collect();
    for i in others {
        let more = events[i].more_mut();
        more.recurrence_id = more.recurrence_id.as_ref().map(moved);
    }
}

/// Saves what the editor holds and returns the index of the event that now carries it.
///
/// `target` is the event that was opened, with the occurrence it was opened on: `(index, original, shown)`,
/// where `original` is the occurrence's start on the event's own clock and `shown` the start the editor first
/// showed, on the same clock (they differ for nothing today; a moved occurrence is its own event). `None`
/// adds a new event. `uid` is a fresh identifier, used when a new event or a new series is made.
pub fn apply(
    events: &mut Vec<Event>,
    target: Option<(usize, i64)>,
    scope: Scope,
    draft: &Draft,
    uid: &str,
    stamp: Option<Time>,
    utc_offset: i32,
) -> usize {
    let Some((index, original)) = target.filter(|(i, _)| *i < events.len()) else {
        let mut ev = Event::new(uid, draft.start);
        fill(&mut ev, draft, stamp);
        ev.rule = draft.rule.clone().map(Box::new);
        events.push(ev);
        return events.len() - 1;
    };
    let (start, own) = (events[index].start.at.to_secs(), events[index].start.zone);
    let scope = match scope {
        _ if !is_series(&events[index]) => Scope::All,
        Scope::Following if original <= start => Scope::All,
        s => s,
    };
    match scope {
        Scope::One => {
            // a copy without the rule stands in for this occurrence
            let mut ev = events[index].clone();
            ev.rule = None;
            let more = ev.more_mut();
            more.exdates.clear();
            more.recurrence_id = Some(time_like(&events[index].start, original));
            // a line of the series that names the rule in another form must not come along
            more.lines
                .retain(|l| !l.as_bytes().get(..5).is_some_and(|p| p.eq_ignore_ascii_case(b"RRULE")));
            fill(&mut ev, draft, stamp);
            events.push(ev);
            events.len() - 1
        }
        Scope::Following => {
            let mut ev = events[index].clone();
            let old_uid = core::mem::replace(&mut ev.uid, uid.into());
            let rest = truncate(events, index, original, utc_offset);
            if let Some(more) = ev.more.as_deref_mut() {
                more.exdates.retain(|x| on_clock(x, own, utc_offset) >= original);
            }
            fill(&mut ev, draft, stamp);
            ev.rule = draft.rule.clone().map(Box::new);
            if let (Some(rule), Some(rest)) = (ev.rule.as_deref_mut(), rest) {
                // the editor shows no count: what the old series had left goes on
                rule.count = rule.count.map(|_| rest);
            }
            // the occurrences replaced from here on belong to the new series
            let later: Vec<usize> = overrides(events, &old_uid)
                .filter(|&i| {
                    events[i]
                        .more()
                        .recurrence_id
                        .is_some_and(|r| on_clock(&r, own, utc_offset) >= original)
                })
                .collect();
            later.into_iter().for_each(|i| events[i].uid = uid.into());
            events.push(ev);
            let new = events.len() - 1;
            shift(events, new, draft.start.at.to_secs() - original, utc_offset, own);
            new
        }
        Scope::All => {
            // the editor showed one occurrence: the series moves by as much as that occurrence was moved
            let series = is_series(&events[index]);
            let delta = draft.start.at.to_secs() - original;
            let length = draft.end.at.to_secs() - draft.start.at.to_secs();
            let mut whole = draft.clone();
            if series {
                whole.start = time_like(&draft.start, start + delta);
                whole.end = time_like(&draft.end, start + delta + length);
            }
            fill(&mut events[index], &whole, stamp);
            if events[index].more().recurrence_id.is_none() {
                events[index].rule = draft.rule.clone().map(Box::new);
            }
            if series {
                shift(events, index, delta, utc_offset, own);
            }
            index
        }
    }
}

/// Makes the replaced occurrence `index` an event of its own with the identifier `uid`: its date is removed
/// from the series it belonged to. Used when it moves to another calendar.
pub fn make_standalone(events: &mut [Event], index: usize, uid: &str) {
    let Some(rid) = events.get(index).and_then(|e| e.more().recurrence_id) else {
        return;
    };
    let old = core::mem::replace(&mut events[index].uid, uid.into());
    events[index].more_mut().recurrence_id = None;
    if let Some(master) = events
        .iter_mut()
        .find(|e| !old.is_empty() && e.uid == old && is_series(e))
    {
        master.more_mut().exdates.push(rid);
    }
}

/// Takes the events with the identifier of event `index` out of the list (the event, or a series with its
/// replaced occurrences), in their order: for moving them to another calendar.
pub fn take_with_uid(events: &mut Vec<Event>, index: usize) -> Vec<Event> {
    let Some(uid) = events.get(index).map(|e| e.uid.clone()) else {
        return Vec::new();
    };
    let mut i = 0;
    let (out, keep): (Vec<Event>, Vec<Event>) = core::mem::take(events).into_iter().partition(|e| {
        i += 1;
        i - 1 == index || (!uid.is_empty() && e.uid == uid)
    });
    *events = keep;
    out
}

/// Puts the zone names of `from` into `into` and gives every time of `events` the index its zone has there.
/// A zone that finds no room (the list is full) becomes plain local time.
pub(crate) fn rezone(events: &mut [Event], from: &[String], into: &mut Vec<String>) {
    let map: Vec<Zone> = from
        .iter()
        .map(|name| match into.iter().position(|z| z == name) {
            Some(i) => Zone::Tzid(i as u16),
            None if into.len() < 256 => {
                into.push(name.clone());
                Zone::Tzid(into.len() as u16 - 1)
            }
            None => Zone::Floating,
        })
        .collect();
    let fix = |t: &mut Time| {
        if let Zone::Tzid(i) = t.zone {
            t.zone = map.get(i as usize).copied().unwrap_or(Zone::Floating);
        }
    };
    for ev in events {
        fix(&mut ev.start);
        ev.end.iter_mut().for_each(fix);
        if let Some(more) = ev.more.as_deref_mut() {
            more.recurrence_id.iter_mut().for_each(fix);
            more.exdates.iter_mut().for_each(fix);
        }
    }
}

/// Moves events that came out of calendar `from` into calendar `into`.
pub fn move_into(into: &mut Calendar, mut events: Vec<Event>, from: &Calendar) {
    rezone(&mut events, &from.tzids, &mut into.tzids);
    into.events.append(&mut events);
}
