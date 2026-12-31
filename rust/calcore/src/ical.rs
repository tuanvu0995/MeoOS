//! Reader for iCalendar files (RFC 5545). It interprets the subset the app shows and edits (see [`crate::event`])
//! and keeps every other line as text, so a file from another program is written back without loss.
//! The reader never fails on a malformed line: what it cannot interpret is kept as text. It refuses only a
//! file that is too large, is not UTF-8, or holds no `VCALENDAR`. The writer is [`crate::ical_write`].

use crate::date::Date;
use crate::event::{Alarm, Calendar, Event, Time};
use crate::ical_value::{
    ieq, parse_duration, parse_rule, parse_zoned, split, split_unquoted, time_params, unescape, Prop,
};
use crate::MAX_FILE_BYTES;
use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;

/// Why a file was refused.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Error {
    /// Larger than [`MAX_FILE_BYTES`].
    TooLarge,
    /// Not UTF-8 text.
    NotText,
    /// No `BEGIN:VCALENDAR` line.
    NotCalendar,
}

impl Error {
    /// A short message for the status bar or a dialog.
    pub fn message(self) -> &'static str {
        match self {
            Error::TooLarge => "File is larger than 2 MB",
            Error::NotText => "File is not UTF-8 text",
            Error::NotCalendar => "Not a calendar file",
        }
    }
}

/// Unfolds the file into logical lines.
struct Lines<'a> {
    data: &'a [u8],
    pos: usize,
}

impl Lines<'_> {
    /// Puts the next logical line (continuation lines joined, line end and leading blanks removed) into `buf`;
    /// false at the end.
    fn next(&mut self, buf: &mut Vec<u8>) -> bool {
        buf.clear();
        if self.pos >= self.data.len() {
            return false;
        }
        loop {
            let rest = &self.data[self.pos..];
            let n = rest.iter().position(|&b| b == b'\n').unwrap_or(rest.len());
            let line = &rest[..n];
            buf.extend_from_slice(line.strip_suffix(b"\r").unwrap_or(line));
            self.pos += (n + 1).min(rest.len());
            match self.data.get(self.pos) {
                Some(b' ') | Some(b'\t') => self.pos += 1,
                _ => break,
            }
        }
        // a line that continues an empty line may start with a blank; written back it would be read as a
        // continuation of the line before it
        let blanks = buf.iter().take_while(|&&b| b == b' ' || b == b'\t').count();
        buf.drain(..blanks);
        true
    }
}

/// Appends the logical lines between two positions of the file to `out`.
fn copy_lines(data: &[u8], from: usize, to: usize, out: &mut Vec<String>) {
    let mut lines = Lines {
        data: &data[..to],
        pos: from,
    };
    let mut buf = Vec::new();
    while lines.next(&mut buf) {
        if let Ok(s) = core::str::from_utf8(&buf) {
            if !s.is_empty() {
                out.push(s.into());
            }
        }
    }
}

// one bit per interpreted property that may appear once; a second one is kept as text
const UID: u16 = 1;
const SUMMARY: u16 = 2;
const LOCATION: u16 = 4;
const DESCRIPTION: u16 = 8;
const DTSTAMP: u16 = 16;
const DTSTART: u16 = 32;
const DTEND: u16 = 64;
const DURATION: u16 = 128;
const RRULE: u16 = 256;
const RECURRENCE_ID: u16 = 512;

/// An event while its lines are read.
struct EventReader {
    ev: Event,
    seen: u16,
    /// Where its `BEGIN` line starts, to keep the whole event as text if it has no usable start.
    begin: usize,
}

impl EventReader {
    fn new(begin: usize) -> EventReader {
        let epoch = Date {
            year: 1970,
            month: 1,
            day: 1,
        };
        EventReader {
            ev: Event::new("", Time::date(epoch)),
            seen: 0,
            begin,
        }
    }

    /// Interprets one property line; false when the line must be kept as text.
    fn prop(&mut self, p: &Prop, tzids: &mut Vec<String>) -> bool {
        const KNOWN: [(&str, u16); 11] = [
            ("UID", UID),
            ("SUMMARY", SUMMARY),
            ("LOCATION", LOCATION),
            ("DESCRIPTION", DESCRIPTION),
            ("DTSTAMP", DTSTAMP),
            ("DTSTART", DTSTART),
            ("DTEND", DTEND),
            ("DURATION", DURATION),
            ("RRULE", RRULE),
            ("RECURRENCE-ID", RECURRENCE_ID),
            ("EXDATE", 0),
        ];
        let Some(&(name, bit)) = KNOWN.iter().find(|(n, _)| ieq(n, p.name)) else {
            return false;
        };
        let is_text = bit & (UID | SUMMARY | LOCATION | DESCRIPTION) != 0;
        // an empty text value is kept as a line: an empty field is not written, and its parameters would be lost
        if is_text && p.value.is_empty() {
            return false;
        }
        if self.seen & bit != 0 {
            return false;
        }
        let ev = &mut self.ev;
        let mut kept = String::new();
        match bit {
            UID => ev.uid = p.value.into(),
            SUMMARY => ev.summary = unescape(p.value),
            LOCATION => ev.location = unescape(p.value),
            DESCRIPTION => ev.description = unescape(p.value),
            DURATION | RRULE if !p.params.is_empty() => return false,
            DURATION => match parse_duration(p.value) {
                Some(d) if d >= 0 => ev.more_mut().duration = Some(d),
                _ => return false,
            },
            RRULE => match parse_rule(p.value) {
                Some(rule) => ev.rule = Some(Box::new(rule)),
                None => return false,
            },
            _ => {
                let tp = time_params(p.params);
                if bit == 0 {
                    let mut dates = Vec::new();
                    for v in p.value.split(',') {
                        match parse_zoned(v, tp.tzid, tzids) {
                            Some(t) => dates.push(t),
                            None => return false,
                        }
                    }
                    ev.more_mut().exdates.append(&mut dates);
                    // unknown parameters are kept once for all EXDATE lines
                    if ev.more().params.iter().any(|(n, _)| *n == "EXDATE") {
                        return true;
                    }
                } else {
                    let Some(t) = parse_zoned(p.value, tp.tzid, tzids) else {
                        return false;
                    };
                    match bit {
                        DTSTAMP => ev.stamp = Some(t),
                        DTSTART => ev.start = t,
                        DTEND => ev.end = Some(t),
                        _ => ev.more_mut().recurrence_id = Some(t),
                    }
                }
                kept = tp.rest;
            }
        }
        if is_text {
            kept = p.params.into();
        }
        if !kept.is_empty() {
            ev.more_mut().params.push((name, kept));
        }
        self.seen |= bit;
        true
    }
}

/// A `VALARM` while its lines are read.
struct AlarmReader {
    alarm: Alarm,
    display: bool,
    triggered: bool,
    /// Something in it is outside the subset: the whole alarm is kept as text.
    foreign: bool,
    begin: usize,
}

impl AlarmReader {
    fn new(begin: usize) -> AlarmReader {
        AlarmReader {
            alarm: Alarm::default(),
            display: false,
            triggered: false,
            foreign: false,
            begin,
        }
    }

    fn prop(&mut self, line: &str, p: Option<&Prop>) {
        let Some(p) = p else {
            return self.alarm.lines.push(line.into());
        };
        match p.name.to_ascii_uppercase().as_str() {
            "ACTION" if !self.display && p.params.is_empty() && ieq(p.value.trim(), "DISPLAY") => self.display = true,
            "TRIGGER" if !self.triggered => {
                // a trigger relative to the start; one relative to the end or at a fixed time is not interpreted
                let plain = split_unquoted(p.params.get(1..).unwrap_or(""), b';')
                    .all(|s| s.is_empty() || ieq(s, "VALUE=DURATION") || ieq(s, "RELATED=START"));
                match parse_duration(p.value).and_then(|d| i32::try_from(d).ok()) {
                    Some(d) if plain => (self.alarm.trigger, self.triggered) = (d, true),
                    _ => self.foreign = true,
                }
            }
            "DESCRIPTION" if self.alarm.description.is_empty() && p.params.is_empty() && !p.value.is_empty() => {
                self.alarm.description = unescape(p.value)
            }
            "ACTION" | "TRIGGER" | "DESCRIPTION" => self.foreign = true,
            _ => self.alarm.lines.push(line.into()),
        }
    }
}

/// Where the reader is in the file.
enum State {
    /// Outside any calendar.
    Top,
    /// Directly inside `VCALENDAR`.
    Calendar,
    /// Inside a `VEVENT`.
    Event,
    /// Inside a `VALARM` of an event.
    Alarm,
    /// Inside a component that is kept as text; `Reader::open` holds the names still to be closed.
    Text,
}

/// One content line as the reader looks at it.
struct Line<'a> {
    text: &'a str,
    prop: Option<Prop<'a>>,
    /// The component name when the line is `BEGIN:name` or `END:name`.
    begin: Option<&'a str>,
    end: Option<&'a str>,
    /// Where the line starts in the file, and where the next one does.
    start: usize,
    next: usize,
}

struct Reader<'a> {
    data: &'a [u8],
    cal: Calendar,
    /// `VCALENDAR` objects seen; the properties of the first one are kept.
    calendars: u32,
    state: State,
    event: Option<EventReader>,
    alarm: Option<AlarmReader>,
    open: Vec<String>,
}

impl Reader<'_> {
    fn line(&mut self, l: &Line) {
        match self.state {
            State::Top => {
                if l.begin.is_some_and(|n| ieq(n, "VCALENDAR")) {
                    self.calendars += 1;
                    self.state = State::Calendar;
                }
            }
            State::Calendar => self.in_calendar(l),
            State::Event => self.in_event(l),
            State::Alarm => self.in_alarm(l),
            State::Text => self.in_text(l),
        }
    }

    fn in_calendar(&mut self, l: &Line) {
        match (l.begin, l.end) {
            (Some(n), _) if ieq(n, "VEVENT") => {
                self.event = Some(EventReader::new(l.start));
                self.state = State::Event;
            }
            (Some(n), _) => {
                self.cal.other.push(l.text.into());
                self.open.push(n.into());
                self.state = State::Text;
            }
            (_, Some(n)) if ieq(n, "VCALENDAR") => self.state = State::Top,
            // an END that closes nothing is dropped
            (_, Some(_)) => {}
            _ if self.calendars == 1 => self.cal.props.push(l.text.into()),
            _ => {}
        }
    }

    fn in_event(&mut self, l: &Line) {
        let Some(e) = &mut self.event else { return };
        match (l.begin, l.end) {
            (Some(n), _) if ieq(n, "VALARM") => {
                self.alarm = Some(AlarmReader::new(l.start));
                self.state = State::Alarm;
            }
            (Some(n), _) => {
                e.ev.more_mut().lines.push(l.text.into());
                self.open.push(n.into());
                self.state = State::Text;
            }
            (_, Some(n)) if ieq(n, "VEVENT") => {
                finish_event(&mut self.cal, self.event.take(), self.data, l.next, true);
                self.state = State::Calendar;
            }
            (_, Some(n)) if ieq(n, "VCALENDAR") => {
                // the event's own END is missing
                finish_event(&mut self.cal, self.event.take(), self.data, l.start, false);
                self.state = State::Top;
            }
            (_, Some(_)) => {}
            _ => {
                if !l.prop.as_ref().is_some_and(|p| e.prop(p, &mut self.cal.tzids)) {
                    e.ev.more_mut().lines.push(l.text.into());
                }
            }
        }
    }

    fn in_alarm(&mut self, l: &Line) {
        let (Some(a), Some(e)) = (&mut self.alarm, &mut self.event) else {
            return;
        };
        match (l.begin, l.end) {
            (Some(n), _) => {
                // a component inside an alarm: keep the alarm as text from its first line
                copy_lines(self.data, a.begin, l.next, &mut e.ev.more_mut().lines);
                self.open.push("VALARM".into());
                self.open.push(n.into());
                self.alarm = None;
                self.state = State::Text;
            }
            (_, Some(n)) if ieq(n, "VALARM") => {
                finish_alarm(&mut e.ev, self.alarm.take(), self.data, l.next, true);
                self.state = State::Event;
            }
            (_, Some(n)) if ieq(n, "VEVENT") || ieq(n, "VCALENDAR") => {
                // the alarm's own END is missing
                finish_alarm(&mut e.ev, self.alarm.take(), self.data, l.start, false);
                self.state = State::Event;
                self.in_event(l);
            }
            (_, Some(_)) => {}
            _ => a.prop(l.text, l.prop.as_ref()),
        }
    }

    fn in_text(&mut self, l: &Line) {
        match &mut self.event {
            Some(e) => e.ev.more_mut().lines.push(l.text.into()),
            None => self.cal.other.push(l.text.into()),
        }
        if let Some(n) = l.begin {
            self.open.push(n.into());
        } else if l.end.is_some() {
            self.open.pop();
            if self.open.is_empty() {
                self.state = if self.event.is_some() {
                    State::Event
                } else {
                    State::Calendar
                };
            }
        }
    }

    /// The end of the file. A file cut off in the middle has components open: they are closed here, so that
    /// the text kept stays well formed.
    fn finish(mut self) -> Calendar {
        let (data, end) = (self.data, self.data.len());
        let mut closers: Vec<String> = self.open.drain(..).rev().map(|n| alloc::format!("END:{n}")).collect();
        match self.event.take() {
            Some(e) if e.seen & DTSTART == 0 => {
                if self.alarm.is_some() {
                    closers.push("END:VALARM".into());
                }
                copy_lines(data, e.begin, end, &mut self.cal.other);
                self.cal.other.append(&mut closers);
                self.cal.other.push("END:VEVENT".into());
            }
            Some(mut e) => {
                e.ev.more_mut().lines.append(&mut closers);
                finish_alarm(&mut e.ev, self.alarm.take(), data, end, false);
                finish_event(&mut self.cal, Some(e), data, end, false);
            }
            None => self.cal.other.append(&mut closers),
        }
        self.cal.events.shrink_to_fit();
        self.cal.props.shrink_to_fit();
        self.cal.other.shrink_to_fit();
        self.cal
    }
}

/// Reads an iCalendar file. Several `VCALENDAR` objects in one file are merged.
pub fn parse(data: &[u8]) -> Result<Calendar, Error> {
    if data.len() > MAX_FILE_BYTES {
        return Err(Error::TooLarge);
    }
    let data = data.strip_prefix(b"\xEF\xBB\xBF").unwrap_or(data);
    let mut cal = Calendar::default();
    // room for every event at once: a list that grows by doubling would need up to twice the memory for a moment
    cal.events.reserve_exact(
        data.windows(12)
            .filter(|w| w.eq_ignore_ascii_case(b"BEGIN:VEVENT"))
            .count(),
    );
    let mut reader = Reader {
        data,
        cal,
        calendars: 0,
        state: State::Top,
        event: None,
        alarm: None,
        open: Vec::new(),
    };
    let mut lines = Lines { data, pos: 0 };
    let mut buf = Vec::new();
    loop {
        let start = lines.pos;
        if !lines.next(&mut buf) {
            break;
        }
        let text = core::str::from_utf8(&buf).map_err(|_| Error::NotText)?;
        if text.is_empty() {
            continue;
        }
        let prop = split(text);
        let marker = |word: &str| prop.as_ref().filter(|p| ieq(p.name, word)).map(|p| p.value.trim());
        let (begin, end) = (marker("BEGIN"), marker("END"));
        reader.line(&Line {
            text,
            prop,
            begin,
            end,
            start,
            next: lines.pos,
        });
    }
    if reader.calendars == 0 {
        return Err(Error::NotCalendar);
    }
    Ok(reader.finish())
}

/// Adds the alarm to the event, or its lines as text when it is not a display alarm with a relative trigger.
/// `data[..end]` ends with the alarm's last line; `closed` tells whether that is its `END` line.
fn finish_alarm(ev: &mut Event, alarm: Option<AlarmReader>, data: &[u8], end: usize, closed: bool) {
    let Some(a) = alarm else { return };
    if a.display && a.triggered && !a.foreign {
        return ev.more_mut().alarms.push(a.alarm);
    }
    let lines = &mut ev.more_mut().lines;
    copy_lines(data, a.begin, end, lines);
    if !closed {
        lines.push("END:VALARM".into());
    }
}

/// Adds the event to the calendar, or its lines as text when it has no usable `DTSTART`.
/// `data[..end]` ends with the event's last line; `closed` tells whether that is its `END` line.
fn finish_event(cal: &mut Calendar, event: Option<EventReader>, data: &[u8], end: usize, closed: bool) {
    let Some(mut e) = event else { return };
    if e.seen & DTSTART == 0 {
        copy_lines(data, e.begin, end, &mut cal.other);
        if !closed {
            cal.other.push("END:VEVENT".into());
        }
        return;
    }
    if let Some(more) = &mut e.ev.more {
        more.exdates.shrink_to_fit();
        more.lines.shrink_to_fit();
        more.params.shrink_to_fit();
        more.alarms.shrink_to_fit();
    }
    cal.events.push(e.ev);
}
