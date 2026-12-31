//! Writer for iCalendar files: the interpreted fields in a fixed order, then every line the reader kept as
//! text. Lines end in CR LF and are folded at 75 bytes, never inside a character.

use crate::date::Weekday;
use crate::event::{Calendar, Event, Freq, Rule, Time, Zone};
use alloc::string::String;
use core::fmt::Write;

/// Written as `PRODID` when the calendar has none.
const PRODID: &str = "PRODID:-//MeoOS//Calendar//EN";
/// Longest line in bytes, without the line end.
const FOLD: usize = 75;

/// Appends one content line, folded.
fn put(out: &mut String, line: &str) {
    let (mut rest, mut room) = (line, FOLD);
    while rest.len() > room {
        let mut cut = room;
        while !rest.is_char_boundary(cut) {
            cut -= 1;
        }
        out.push_str(&rest[..cut]);
        out.push_str("\r\n ");
        (rest, room) = (&rest[cut..], FOLD - 1);
    }
    out.push_str(rest);
    out.push_str("\r\n");
}

/// Appends a TEXT value with its escapes.
fn escape(out: &mut String, text: &str) {
    for c in text.chars() {
        match c {
            '\\' | ';' | ',' => {
                out.push('\\');
                out.push(c);
            }
            '\n' => out.push_str("\\n"),
            '\r' => {}
            _ => out.push(c),
        }
    }
}

/// Appends the digits of a time, e.g. `20261224` or `20261224T093000Z`.
fn time_value(l: &mut String, t: &Time) {
    let (d, a) = (t.at.date, t.at);
    let _ = write!(l, "{:04}{:02}{:02}", d.year, d.month, d.day);
    if t.zone != Zone::Date {
        let _ = write!(l, "T{:02}{:02}{:02}", a.hour, a.minute, a.second);
    }
    if t.zone == Zone::Utc {
        l.push('Z');
    }
}

/// A duration in seconds as `PT15M`, `-P1D`, `P1DT2H` ...
fn duration_value(l: &mut String, secs: i64) {
    if secs < 0 {
        l.push('-');
    }
    let s = secs.unsigned_abs();
    l.push('P');
    if s == 0 {
        l.push_str("T0S");
    } else if s.is_multiple_of(7 * 86_400) {
        let _ = write!(l, "{}W", s / (7 * 86_400));
        return;
    }
    if s >= 86_400 {
        let _ = write!(l, "{}D", s / 86_400);
    }
    let parts = [(s % 86_400 / 3600, 'H'), (s % 3600 / 60, 'M'), (s % 60, 'S')];
    if !s.is_multiple_of(86_400) {
        l.push('T');
        for (n, unit) in parts.into_iter().filter(|(n, _)| *n != 0) {
            let _ = write!(l, "{n}{unit}");
        }
    }
}

fn weekday_name(w: Weekday) -> &'static str {
    ["MO", "TU", "WE", "TH", "FR", "SA", "SU"][w.index() as usize]
}

/// Appends a comma-separated list after `;KEY=`; nothing for an empty list.
fn list<T>(l: &mut String, key: &str, items: &[T], mut item: impl FnMut(&mut String, &T)) {
    for (i, it) in items.iter().enumerate() {
        l.push_str(if i == 0 { key } else { "," });
        item(l, it);
    }
}

/// The value of an `RRULE` line.
pub fn rule_value(l: &mut String, r: &Rule) {
    l.push_str(match r.freq {
        Freq::Daily => "FREQ=DAILY",
        Freq::Weekly => "FREQ=WEEKLY",
        Freq::Monthly => "FREQ=MONTHLY",
        Freq::Yearly => "FREQ=YEARLY",
    });
    if r.interval != 1 {
        let _ = write!(l, ";INTERVAL={}", r.interval);
    }
    if let Some(n) = r.count {
        let _ = write!(l, ";COUNT={n}");
    }
    if let Some(u) = &r.until {
        l.push_str(";UNTIL=");
        time_value(l, u);
    }
    list(l, ";BYMONTH=", &r.by_month, |l, m| {
        let _ = write!(l, "{m}");
    });
    list(l, ";BYMONTHDAY=", &r.by_month_day, |l, d| {
        let _ = write!(l, "{d}");
    });
    list(l, ";BYDAY=", &r.by_day, |l, (ord, day)| {
        if *ord != 0 {
            let _ = write!(l, "{ord}");
        }
        l.push_str(weekday_name(*day));
    });
    if r.week_start != Weekday::Mon {
        l.push_str(";WKST=");
        l.push_str(weekday_name(r.week_start));
    }
}

struct Writer<'a> {
    out: String,
    /// The line being built.
    l: String,
    cal: &'a Calendar,
}

impl Writer<'_> {
    fn flush(&mut self) {
        put(&mut self.out, &self.l);
        self.l.clear();
    }

    /// Starts a line with the property name and the parameters the reader kept for it.
    fn start(&mut self, ev: &Event, name: &str) {
        self.l.push_str(name);
        for (_, params) in ev.more().params.iter().filter(|(n, _)| *n == name) {
            self.l.push_str(params);
        }
    }

    fn text(&mut self, ev: &Event, name: &str, value: &str) {
        if !value.is_empty() {
            self.start(ev, name);
            self.l.push(':');
            escape(&mut self.l, value);
            self.flush();
        }
    }

    fn time(&mut self, ev: &Event, name: &str, t: &Time) {
        self.start(ev, name);
        match t.zone {
            Zone::Date => self.l.push_str(";VALUE=DATE"),
            Zone::Tzid(i) => {
                if let Some(zone) = self.cal.tzids.get(i as usize) {
                    let quote = if zone.contains([':', ';', ',']) { "\"" } else { "" };
                    let _ = write!(self.l, ";TZID={quote}{zone}{quote}");
                }
            }
            _ => {}
        }
        self.l.push(':');
        time_value(&mut self.l, t);
        self.flush();
    }

    fn event(&mut self, ev: &Event) {
        let more = ev.more();
        put(&mut self.out, "BEGIN:VEVENT");
        if !ev.uid.is_empty() {
            self.start(ev, "UID");
            self.l.push(':');
            self.l.push_str(&ev.uid);
            self.flush();
        }
        if let Some(t) = &ev.stamp {
            self.time(ev, "DTSTAMP", t);
        }
        self.time(ev, "DTSTART", &ev.start);
        if let Some(t) = &ev.end {
            self.time(ev, "DTEND", t);
        } else if let Some(d) = more.duration {
            self.l.push_str("DURATION:");
            duration_value(&mut self.l, d);
            self.flush();
        }
        if let Some(r) = &ev.rule {
            self.l.push_str("RRULE:");
            rule_value(&mut self.l, r);
            self.flush();
        }
        for t in &more.exdates {
            self.time(ev, "EXDATE", t);
        }
        if let Some(t) = &more.recurrence_id {
            self.time(ev, "RECURRENCE-ID", t);
        }
        self.text(ev, "SUMMARY", &ev.summary);
        self.text(ev, "LOCATION", &ev.location);
        self.text(ev, "DESCRIPTION", &ev.description);
        for line in &more.lines {
            put(&mut self.out, line);
        }
        for a in &more.alarms {
            put(&mut self.out, "BEGIN:VALARM");
            put(&mut self.out, "ACTION:DISPLAY");
            self.l.push_str("TRIGGER:");
            duration_value(&mut self.l, a.trigger as i64);
            self.flush();
            // a display alarm must have a description: the event's title stands in for an empty one
            let shown = [a.description.as_str(), ev.summary.as_str(), "Reminder"];
            self.l.push_str("DESCRIPTION:");
            escape(&mut self.l, shown.iter().find(|s| !s.is_empty()).unwrap_or(&""));
            self.flush();
            for line in &a.lines {
                put(&mut self.out, line);
            }
            put(&mut self.out, "END:VALARM");
        }
        put(&mut self.out, "END:VEVENT");
    }
}

/// The calendar as the text of an `.ics` file.
pub fn write(cal: &Calendar) -> String {
    let mut w = Writer {
        out: String::new(),
        l: String::new(),
        cal,
    };
    put(&mut w.out, "BEGIN:VCALENDAR");
    if cal.prop("VERSION").is_none() {
        put(&mut w.out, "VERSION:2.0");
    }
    if cal.prop("PRODID").is_none() {
        put(&mut w.out, PRODID);
    }
    for line in cal.props.iter().chain(&cal.other) {
        put(&mut w.out, line);
    }
    for ev in &cal.events {
        w.event(ev);
    }
    put(&mut w.out, "END:VCALENDAR");
    w.out
}
