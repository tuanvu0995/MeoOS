//! The data model: a calendar is a list of events plus everything else its file held, kept as text so that
//! writing the file back loses nothing. Fields that most events leave empty live behind one pointer
//! ([`More`]) to keep an event small: a calendar of several thousand events stays in memory as a whole.

use crate::date::{Date, DateTime, Weekday, DAY};
use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;

/// What clock a [`Time`] is on.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Zone {
    /// A whole day (`VALUE=DATE`); the time of day is 00:00:00.
    Date,
    /// Wall-clock time wherever the reader is (no zone in the file).
    Floating,
    /// UTC (`Z` suffix).
    Utc,
    /// Wall-clock time in a named zone: an index into [`Calendar::tzids`]. Named zones are **not converted**:
    /// such a time is shown as written, like a floating time, and written back with its `TZID`.
    Tzid(u16),
}

/// A date or date-time value of an event.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Time {
    pub at: DateTime,
    pub zone: Zone,
}

impl Time {
    /// A whole-day value.
    pub fn date(date: Date) -> Time {
        Time {
            at: DateTime::midnight(date),
            zone: Zone::Date,
        }
    }

    /// A wall-clock value without a zone.
    pub fn floating(at: DateTime) -> Time {
        Time {
            at,
            zone: Zone::Floating,
        }
    }

    /// A UTC value.
    pub fn utc(at: DateTime) -> Time {
        Time { at, zone: Zone::Utc }
    }

    /// True for a whole-day value.
    pub fn is_date(&self) -> bool {
        self.zone == Zone::Date
    }

    /// Seconds on the local wall clock: a UTC value is moved by `utc_offset` seconds, every other value is
    /// taken as written.
    pub fn local_secs(&self, utc_offset: i32) -> i64 {
        self.at.to_secs() + if self.zone == Zone::Utc { utc_offset as i64 } else { 0 }
    }
}

/// How often a rule repeats.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Freq {
    Daily,
    Weekly,
    Monthly,
    Yearly,
}

/// A repeat rule (`RRULE`). Only rules made of the parts below are read into this type; any other rule stays
/// in [`More::lines`] as text and its event is shown once (see [`Event::has_foreign_rule`]).
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Rule {
    pub freq: Freq,
    /// Every `interval`-th day, week, month or year; at least 1.
    pub interval: u16,
    /// Total number of occurrences, the first one included.
    pub count: Option<u32>,
    /// Last moment an occurrence may start (inclusive).
    pub until: Option<Time>,
    /// `BYDAY`: weekdays, each with an ordinal (0 = every one; 2 = the second, -1 = the last of the month or year).
    pub by_day: Vec<(i8, Weekday)>,
    /// `BYMONTHDAY`: days of the month; negative counts from the end (-1 = last day).
    pub by_month_day: Vec<i8>,
    /// `BYMONTH`: months 1 to 12.
    pub by_month: Vec<u8>,
    /// `WKST`: first day of the week for weekly rules with an interval above 1.
    pub week_start: Weekday,
}

impl Rule {
    /// A rule that repeats every `freq` without an end.
    pub fn every(freq: Freq) -> Rule {
        Rule {
            freq,
            interval: 1,
            count: None,
            until: None,
            by_day: Vec::new(),
            by_month_day: Vec::new(),
            by_month: Vec::new(),
            week_start: Weekday::Mon,
        }
    }
}

/// A reminder that shows a message (`VALARM` with `ACTION:DISPLAY` and a trigger relative to the start).
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Alarm {
    /// Seconds from the start of the occurrence; negative is before it (-900 = 15 minutes before).
    pub trigger: i32,
    /// The text to show; empty means the event's title.
    pub description: String,
    /// Every other line of the alarm, as text.
    pub lines: Vec<String>,
}

/// The fields few events use.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct More {
    /// Length in seconds from `DURATION`, for an event that has no `DTEND`.
    pub duration: Option<i64>,
    /// Set on an event that replaces one occurrence of the repeating event with the same UID: the original
    /// start of that occurrence.
    pub recurrence_id: Option<Time>,
    /// Occurrences that were removed from the series.
    pub exdates: Vec<Time>,
    /// Reminders.
    pub alarms: Vec<Alarm>,
    /// Every line of the event that this crate does not interpret (unknown properties, alarms of other kinds,
    /// nested components), unfolded, in file order. Written back unchanged.
    pub lines: Vec<String>,
    /// Parameters of interpreted properties that are not interpreted themselves, as `(property, ";NAME=value")`.
    pub params: Vec<(&'static str, String)>,
}

static NO_MORE: More = More {
    duration: None,
    recurrence_id: None,
    exdates: Vec::new(),
    alarms: Vec::new(),
    lines: Vec::new(),
    params: Vec::new(),
};

/// One event (`VEVENT`).
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Event {
    pub uid: String,
    pub summary: String,
    pub location: String,
    pub description: String,
    /// `DTSTAMP`: when the event was last written.
    pub stamp: Option<Time>,
    pub start: Time,
    /// `DTEND`: the moment the event ends; for a whole-day event the day after its last day.
    pub end: Option<Time>,
    pub rule: Option<Box<Rule>>,
    pub more: Option<Box<More>>,
}

impl Event {
    /// An event with nothing but an identifier and a start.
    pub fn new(uid: &str, start: Time) -> Event {
        Event {
            uid: uid.into(),
            summary: String::new(),
            location: String::new(),
            description: String::new(),
            stamp: None,
            start,
            end: None,
            rule: None,
            more: None,
        }
    }

    /// The rarely used fields; an empty set when the event has none.
    pub fn more(&self) -> &More {
        self.more.as_deref().unwrap_or(&NO_MORE)
    }

    /// The rarely used fields for writing, created on first use.
    pub fn more_mut(&mut self) -> &mut More {
        self.more.get_or_insert_with(Default::default)
    }

    /// True for a whole-day event.
    pub fn all_day(&self) -> bool {
        self.start.is_date()
    }

    /// Length in seconds: `DTEND` minus `DTSTART`, else `DURATION`, else one day for a whole-day event and
    /// zero for a timed one. Never negative.
    pub fn duration_secs(&self) -> i64 {
        let given = match (&self.end, self.more().duration) {
            (Some(end), _) => Some(end.at.to_secs() - self.start.at.to_secs()),
            (None, d) => d,
        };
        match given {
            Some(d) if d > 0 => d,
            _ if self.all_day() => DAY,
            _ => 0,
        }
    }

    /// The revision number (`SEQUENCE`), which the organizer raises with every change; 0 without one. The
    /// line itself stays among the kept ones.
    pub fn sequence(&self) -> u32 {
        self.more()
            .lines
            .iter()
            .find_map(|l| {
                let (head, value) = l.split_at(l.find(':')?);
                let key = head.split(';').next().unwrap_or(head);
                key.eq_ignore_ascii_case("SEQUENCE")
                    .then(|| value[1..].trim().parse().ok())?
            })
            .unwrap_or(0)
    }

    /// True when the file gave this event a repeat rule that is outside the supported subset. The rule is
    /// kept and written back; the event is shown on its start only.
    pub fn has_foreign_rule(&self) -> bool {
        self.rule.is_none()
            && self
                .more()
                .lines
                .iter()
                .any(|l| l.as_bytes().get(..5).is_some_and(|p| p.eq_ignore_ascii_case(b"RRULE")))
    }
}

/// One calendar: the content of one `.ics` file.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Calendar {
    /// The calendar's own properties (`VERSION`, `PRODID`, `X-WR-CALNAME` ...), as text.
    pub props: Vec<String>,
    pub events: Vec<Event>,
    /// Every line of the components this crate does not interpret (`VTIMEZONE`, `VTODO`, events without a
    /// usable start ...), unfolded, in file order. Written back unchanged.
    pub other: Vec<String>,
    /// Names of the time zones that [`Zone::Tzid`] values refer to.
    pub tzids: Vec<String>,
}

impl Calendar {
    /// The value of the first calendar property called `name` (compared without case), e.g. `X-WR-CALNAME`.
    pub fn prop(&self, name: &str) -> Option<&str> {
        self.props.iter().find_map(|l| {
            let (head, value) = l.split_at(l.find(':')?);
            let key = head.split(';').next().unwrap_or(head);
            key.eq_ignore_ascii_case(name).then(|| &value[1..])
        })
    }
}
