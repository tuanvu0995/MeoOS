//! Expanding repeating events: the occurrences of one rule, and the occurrences of a whole calendar inside a
//! time range with removed dates (`EXDATE`) and replaced occurrences (`RECURRENCE-ID`) applied.
//!
//! A rule is expanded on the event's own clock (the clock `DTSTART` is written on), so every occurrence keeps
//! the start's time of day. Results are on the local wall clock: UTC events are moved by the fixed offset the
//! caller passes. Work is bounded: a rule gives up after [`MAX_STEPS`] candidate periods.

use crate::date::{days_in_month, weekday_of, Date, DAY, MAX_DAYS};
use crate::event::{Event, Freq, Rule, Time, Zone};
use alloc::vec::Vec;

/// Most periods (days, weeks, months or years) one expansion looks at. Reached only by a rule with a `COUNT`
/// that started centuries before the range, or one that almost never matches.
pub const MAX_STEPS: u32 = 200_000;

/// No occurrence starts at or after this moment (2100-01-01): the end of the range the app shows.
pub const HORIZON: i64 = 4_102_444_800;

/// One occurrence of an event, on the local wall clock.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Occurrence {
    /// Index of the event in the list that was expanded.
    pub event: usize,
    /// Seconds since 1970-01-01 00:00 local time.
    pub start: i64,
    /// End, not included; equal to `start` for an event without a length.
    pub end: i64,
    pub all_day: bool,
    /// The start the rule gave this occurrence, on the event's own clock: the value to put into an `EXDATE`
    /// or `RECURRENCE-ID` when this one occurrence is deleted or changed.
    pub original: i64,
}

/// Day of the month `v` (negative counts from the end) in a month of `dim` days, if the month has it.
fn month_day(v: i8, dim: u8) -> Option<u8> {
    let d = if v > 0 { v as i16 } else { dim as i16 + 1 + v as i16 };
    (1..=dim as i16).contains(&d).then_some(d as u8)
}

/// Adds the days of one month that the rule selects; `default` is the day used by a rule without day parts.
fn month_days(rule: &Rule, year: u16, month: u8, default: u8, out: &mut Vec<i32>) {
    let dim = days_in_month(year, month);
    let first = Date { year, month, day: 1 }.to_days();
    let by_day = |d: u8| {
        let wd = weekday_of(first + d as i32 - 1);
        rule.by_day.is_empty()
            || rule.by_day.iter().any(|&(ord, w)| {
                w == wd
                    && (ord == 0
                        || ord as i16 == ((d - 1) / 7 + 1) as i16
                        || -(ord as i16) == ((dim - d) / 7 + 1) as i16)
            })
    };
    let mut add = |d: u8| out.push(first + d as i32 - 1);
    if !rule.by_month_day.is_empty() {
        rule.by_month_day
            .iter()
            .filter_map(|&v| month_day(v, dim))
            .filter(|&d| by_day(d))
            .for_each(&mut add);
    } else if !rule.by_day.is_empty() {
        (1..=dim).filter(|&d| by_day(d)).for_each(&mut add);
    } else if default <= dim {
        add(default);
    }
}

/// Adds the days of one year that `BYDAY` selects when its ordinals count inside the year (`20MO`, `-1SU`).
fn year_weekdays(rule: &Rule, year: u16, out: &mut Vec<i32>) {
    let first = Date { year, month: 1, day: 1 }.to_days();
    let last = Date {
        year,
        month: 12,
        day: 31,
    }
    .to_days();
    for &(ord, w) in &rule.by_day {
        let from_start = first + w.days_after(weekday_of(first)) as i32;
        let from_end = last - weekday_of(last).days_after(w) as i32;
        match ord {
            0 => out.extend((from_start..=last).step_by(7)),
            n if n > 0 => out.push(from_start + (n as i32 - 1) * 7),
            n => out.push(from_end + (n as i32 + 1) * 7),
        }
    }
    out.retain(|d| (first..=last).contains(d));
}

/// True when `day` passes the parts of the rule that only remove days (used by daily and weekly rules).
fn passes(rule: &Rule, day: i32) -> bool {
    let d = Date::from_days(day);
    let dim = days_in_month(d.year, d.month);
    (rule.by_month.is_empty() || rule.by_month.contains(&d.month))
        && (rule.by_month_day.is_empty() || rule.by_month_day.iter().any(|&v| month_day(v, dim) == Some(d.day)))
}

/// Puts the days of period `k` (0 holds the start) into `out`, in order, and returns the first day of the
/// period; `None` past the last representable year.
fn period(rule: &Rule, start: Date, k: i64, out: &mut Vec<i32>) -> Option<i32> {
    out.clear();
    let step = k * rule.interval as i64;
    let d0 = start.to_days();
    let first = match rule.freq {
        Freq::Daily => {
            let day = i32::try_from(d0 as i64 + step).ok()?;
            let on_day = rule.by_day.is_empty() || rule.by_day.iter().any(|&(_, w)| w == weekday_of(day));
            if on_day && passes(rule, day) {
                out.push(day);
            }
            day
        }
        Freq::Weekly => {
            let week0 = d0 - start.weekday().days_after(rule.week_start) as i32;
            let week = i32::try_from(week0 as i64 + step * 7).ok()?;
            if rule.by_day.is_empty() {
                out.push(week + (d0 - week0));
            }
            out.extend(
                rule.by_day
                    .iter()
                    .map(|&(_, w)| week + w.days_after(rule.week_start) as i32),
            );
            out.retain(|&d| passes(rule, d));
            week
        }
        Freq::Monthly => {
            let months = start.year as i64 * 12 + start.month as i64 - 1 + step;
            let (year, month) = (u16::try_from(months / 12).ok()?, (months % 12 + 1) as u8);
            if rule.by_month.is_empty() || rule.by_month.contains(&month) {
                month_days(rule, year, month, start.day, out);
            }
            Date { year, month, day: 1 }.to_days()
        }
        Freq::Yearly => {
            let year = u16::try_from(start.year as i64 + step).ok()?;
            let days_only = rule.by_month.is_empty() && rule.by_month_day.is_empty();
            if days_only && rule.by_day.iter().any(|&(ord, _)| ord != 0) {
                year_weekdays(rule, year, out);
            } else if !rule.by_month.is_empty() {
                rule.by_month
                    .iter()
                    .for_each(|&m| month_days(rule, year, m, start.day, out));
            } else if days_only && rule.by_day.is_empty() {
                month_days(rule, year, start.month, start.day, out);
            } else {
                (1..=12).for_each(|m| month_days(rule, year, m, start.day, out));
            }
            Date { year, month: 1, day: 1 }.to_days()
        }
    };
    if first > MAX_DAYS {
        return None;
    }
    out.sort_unstable();
    out.dedup();
    Some(first)
}

/// Calls `f` with the start of every occurrence of `rule` that starts in `from..to`, in order, until `f`
/// returns false. `start` is the event's start and always the first occurrence; `until` is the rule's
/// `UNTIL` on the same clock as `start`. All values are seconds on that clock.
pub fn instances(start: i64, rule: &Rule, until: Option<i64>, from: i64, to: i64, f: &mut dyn FnMut(i64) -> bool) {
    // the start is shown even when UNTIL lies before it: an event is never hidden by its own rule
    if start >= from && start < to && !f(start) {
        return;
    }
    let to = to.min(until.map_or(i64::MAX, |u| u.saturating_add(1)));
    let limit = rule.count.unwrap_or(u32::MAX);
    if start >= to {
        return;
    }
    let (d0, time) = (start.div_euclid(DAY) as i32, start.rem_euclid(DAY));
    let date = Date::from_days(d0);
    // without COUNT nothing depends on the occurrences before the range: start one period before it
    let mut k = 0i64;
    if rule.count.is_none() && from > start {
        let days = (from - start) / DAY;
        let periods = match rule.freq {
            Freq::Daily => days,
            Freq::Weekly => days / 7,
            Freq::Monthly => days / 31,
            Freq::Yearly => days / 366,
        };
        k = (periods / rule.interval as i64 - 1).max(0);
    }
    let mut days = Vec::new();
    let mut made = 1u32;
    for _ in 0..MAX_STEPS {
        let Some(first) = period(rule, date, k, &mut days) else {
            return;
        };
        if first as i64 * DAY >= to {
            return;
        }
        for &day in days.iter().filter(|&&d| d > d0) {
            let t = day as i64 * DAY + time;
            if made >= limit || t >= to {
                return;
            }
            made += 1;
            if t >= from && !f(t) {
                return;
            }
        }
        k += 1;
    }
}

/// A list of events prepared for expansion.
pub struct Series<'a> {
    events: &'a [Event],
    /// Indexes of the events that replace one occurrence of another event.
    overrides: Vec<u32>,
    utc_offset: i32,
}

impl<'a> Series<'a> {
    /// `utc_offset` is the local time zone in seconds east of UTC; it places UTC events on the local clock.
    pub fn new(events: &'a [Event], utc_offset: i32) -> Series<'a> {
        let overrides = (0..events.len())
            .filter(|&i| events[i].more().recurrence_id.is_some())
            .map(|i| i as u32)
            .collect();
        Series {
            events,
            overrides,
            utc_offset,
        }
    }

    /// Seconds of `t` on the clock of an event whose start is in zone `own`.
    fn on_clock(&self, t: &Time, own: Zone) -> i64 {
        let shift = match (t.zone == Zone::Utc, own == Zone::Utc) {
            (true, false) => self.utc_offset as i64,
            (false, true) => -(self.utc_offset as i64),
            _ => 0,
        };
        t.at.to_secs() + shift
    }

    /// True when `t` (an occurrence start on the clock of zone `own`) is the moment `mark` names; a whole-day
    /// `mark` names every moment of its day.
    fn names(&self, mark: &Time, own: Zone, t: i64) -> bool {
        if mark.is_date() {
            mark.at.to_secs() == t.div_euclid(DAY) * DAY
        } else {
            self.on_clock(mark, own) == t
        }
    }

    /// Calls `f` for every occurrence of event `index` that overlaps `from..to` (local seconds), in order,
    /// until `f` returns false.
    pub fn each(&self, index: usize, from: i64, to: i64, f: &mut dyn FnMut(Occurrence) -> bool) {
        let Some(ev) = self.events.get(index) else { return };
        let own = ev.start.zone;
        let shift = if own == Zone::Utc { self.utc_offset as i64 } else { 0 };
        let (start, len) = (ev.start.at.to_secs(), ev.duration_secs());
        let mut emit = |t: i64, original: i64| {
            let s = t + shift;
            // an event without a length is in the range when its start is
            let inside = s < to && (s + len > from || s >= from);
            !inside
                || f(Occurrence {
                    event: index,
                    start: s,
                    end: s + len,
                    all_day: ev.all_day(),
                    original,
                })
        };
        let more = ev.more();
        let rule = match (&ev.rule, &more.recurrence_id) {
            (Some(rule), None) => rule,
            (_, rid) => {
                emit(start, rid.as_ref().map_or(start, |r| self.on_clock(r, own)));
                return;
            }
        };
        let until = rule.until.map(|u| {
            if u.is_date() {
                u.at.to_secs() + DAY - 1
            } else {
                self.on_clock(&u, own)
            }
        });
        let (from_own, to_own) = (from.saturating_sub(shift + len), to.saturating_sub(shift).min(HORIZON));
        instances(start, rule, until, from_own, to_own, &mut |t| {
            let removed = more.exdates.iter().any(|x| self.names(x, own, t));
            let replaced = self.overrides.iter().any(|&o| {
                let other = &self.events[o as usize];
                other.uid == ev.uid && other.more().recurrence_id.is_some_and(|r| self.names(&r, own, t))
            });
            removed || replaced || emit(t, t)
        });
    }

    /// Appends every occurrence that overlaps `from..to` (local seconds) to `out`, sorted by start, and
    /// returns false when it stopped at `limit` occurrences.
    pub fn occurrences(&self, from: i64, to: i64, limit: usize, out: &mut Vec<Occurrence>) -> bool {
        let (first, mut complete) = (out.len(), true);
        for i in 0..self.events.len() {
            self.each(i, from, to, &mut |o| {
                complete = out.len() - first < limit;
                if complete {
                    out.push(o);
                }
                complete
            });
            if !complete {
                break;
            }
        }
        out[first..].sort_unstable_by_key(|o| (o.start, o.event));
        complete
    }

    /// The first occurrence of event `index` that starts after `after` (local seconds).
    pub fn next(&self, index: usize, after: i64) -> Option<Occurrence> {
        let mut found = None;
        self.each(index, after.saturating_add(1), HORIZON, &mut |o| {
            if o.start > after {
                found = Some(o);
            }
            found.is_none()
        });
        found
    }
}
