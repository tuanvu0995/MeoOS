//! Tests of the iCalendar reader and writer: the supported subset, loss-free round trips of everything else,
//! and input that is damaged on purpose.

use calcore::date::{Date, DateTime, Weekday};
use calcore::event::{Alarm, Calendar, Event, Freq, Rule, Time, Zone};
use calcore::ical::{parse, Error};
use calcore::ical_write::write;
use calcore::MAX_FILE_BYTES;

fn dt(y: u16, m: u8, d: u8, h: u8, mi: u8) -> DateTime {
    DateTime::new(Date::new(y, m, d).unwrap(), h, mi, 0).unwrap()
}

/// A calendar file around the given event lines.
fn wrap(body: &str) -> String {
    format!(
        "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//test//EN\r\nBEGIN:VEVENT\r\n{body}END:VEVENT\r\nEND:VCALENDAR\r\n"
    )
}

fn one(body: &str) -> (Calendar, Event) {
    let cal = parse(wrap(body).as_bytes()).unwrap();
    assert_eq!(cal.events.len(), 1, "{:?}", cal.other);
    let ev = cal.events[0].clone();
    (cal, ev)
}

/// Writes the calendar and checks that the text is a fixed point: reading it gives the same events, and from
/// then on reading and writing change nothing at all.
fn stable(cal: &Calendar) -> String {
    let text = write(cal);
    let again = parse(text.as_bytes()).unwrap();
    assert_eq!(again.events.len(), cal.events.len());
    assert_eq!(write(&again), text);
    assert_eq!(parse(text.as_bytes()).unwrap(), again);
    for (a, b) in again.events.iter().zip(&cal.events) {
        assert_eq!(
            (&a.uid, &a.summary, &a.location, &a.description),
            (&b.uid, &b.summary, &b.location, &b.description)
        );
        assert_eq!((a.stamp, a.start, a.end, &a.rule), (b.stamp, b.start, b.end, &b.rule));
        assert_eq!(
            (&a.more().exdates, a.more().recurrence_id, a.more().duration),
            (&b.more().exdates, b.more().recurrence_id, b.more().duration)
        );
        assert_eq!(
            (&a.more().lines, a.more().alarms.len()),
            (&b.more().lines, b.more().alarms.len())
        );
    }
    assert_eq!((&again.other, &again.tzids), (&cal.other, &cal.tzids));
    text
}

#[test]
fn reads_the_basic_fields() {
    let (cal, ev) = one(
        "UID:a1@example\r\nDTSTAMP:20261224T073814Z\r\nDTSTART:20261224T093000Z\r\nDTEND:20261224T103000Z\r\n\
         SUMMARY:Stand-up\r\nLOCATION:Room 2\r\nDESCRIPTION:Bring notes\r\n",
    );
    assert_eq!(ev.uid, "a1@example");
    assert_eq!(ev.summary, "Stand-up");
    assert_eq!(ev.location, "Room 2");
    assert_eq!(ev.description, "Bring notes");
    assert_eq!(ev.start, Time::utc(dt(2026, 12, 24, 9, 30)));
    assert_eq!(ev.end, Some(Time::utc(dt(2026, 12, 24, 10, 30))));
    assert_eq!(ev.stamp.unwrap().at.second, 14);
    assert_eq!(ev.duration_secs(), 3600);
    assert!(!ev.all_day() && ev.rule.is_none() && ev.more.is_none());
    assert_eq!(cal.prop("version"), Some("2.0"));
    assert_eq!(cal.prop("PRODID"), Some("-//test//EN"));
    stable(&cal);
}

#[test]
fn the_four_time_forms() {
    let (cal, ev) = one("UID:1\r\nDTSTART;VALUE=DATE:20261224\r\nDTEND;VALUE=DATE:20261226\r\n");
    assert_eq!(ev.start, Time::date(Date::new(2026, 12, 24).unwrap()));
    assert!(ev.all_day());
    assert_eq!(ev.duration_secs(), 2 * 86_400);
    assert!(stable(&cal).contains("DTSTART;VALUE=DATE:20261224\r\n"));

    let (cal, ev) = one("UID:1\r\nDTSTART:20261224T093000\r\n");
    assert_eq!(ev.start.zone, Zone::Floating);
    assert_eq!(ev.duration_secs(), 0);
    assert!(stable(&cal).contains("DTSTART:20261224T093000\r\n"));

    let (cal, ev) = one(
        "UID:1\r\nDTSTART;TZID=Asia/Ho_Chi_Minh:20261224T093000\r\nDTEND;TZID=Asia/Ho_Chi_Minh:20261224T100000\r\n",
    );
    assert_eq!(ev.start.zone, Zone::Tzid(0));
    assert_eq!(ev.end.unwrap().zone, Zone::Tzid(0));
    assert_eq!(cal.tzids, ["Asia/Ho_Chi_Minh"]);
    assert!(stable(&cal).contains("DTSTART;TZID=Asia/Ho_Chi_Minh:20261224T093000\r\n"));

    let (cal, ev) = one("UID:1\r\nDTSTART:20261224T093000Z\r\n");
    assert_eq!(ev.start.zone, Zone::Utc);
    // a UTC time moves with the offset, a written wall-clock time does not
    assert_eq!(ev.start.local_secs(7 * 3600) - ev.start.local_secs(0), 7 * 3600);
    assert_eq!(Time::floating(ev.start.at).local_secs(7 * 3600), ev.start.at.to_secs());
    stable(&cal);

    // an all-day event without an end lasts one day; a date without VALUE=DATE is still a date
    let (_, ev) = one("UID:1\r\nDTSTART:20261224\r\n");
    assert!(ev.all_day());
    assert_eq!(ev.duration_secs(), 86_400);
}

#[test]
fn duration_instead_of_end() {
    let (cal, ev) = one("UID:1\r\nDTSTART:20261224T090000\r\nDURATION:PT1H30M\r\n");
    assert_eq!(ev.duration_secs(), 5400);
    assert!(stable(&cal).contains("DURATION:PT1H30M\r\n"));
    for (text, secs) in [
        ("P1D", 86_400),
        ("P2W", 14 * 86_400),
        ("P1DT2H", 93_600),
        ("PT45S", 45),
        ("PT0S", 0),
    ] {
        let (cal, ev) = one(&format!("UID:1\r\nDTSTART:20261224T090000\r\nDURATION:{text}\r\n"));
        assert_eq!(ev.more().duration, Some(secs), "{text}");
        assert!(stable(&cal).contains(&format!("DURATION:{text}\r\n")));
    }
    // malformed durations stay in the file as text and the event has no length
    for bad in [
        "",
        "P",
        "PT",
        "1H",
        "PT1X",
        "P1H",
        "PT1D",
        "P1",
        "-PT5M",
        "PT99999999999999999999S",
    ] {
        let (cal, ev) = one(&format!("UID:1\r\nDTSTART:20261224T090000\r\nDURATION:{bad}\r\n"));
        assert_eq!(ev.more().duration, None, "{bad}");
        assert!(stable(&cal).contains(&format!("DURATION:{bad}\r\n")));
    }
}

#[test]
fn text_escapes_both_ways() {
    let (cal, ev) =
        one("UID:1\r\nDTSTART:20261224\r\nSUMMARY:a\\, b\\; c\\\\d\r\nDESCRIPTION:line 1\\nline 2\\Nline 3\r\n");
    assert_eq!(ev.summary, "a, b; c\\d");
    assert_eq!(ev.description, "line 1\nline 2\nline 3");
    let text = stable(&cal);
    assert!(text.contains("SUMMARY:a\\, b\\; c\\\\d\r\n"));
    assert!(text.contains("DESCRIPTION:line 1\\nline 2\\nline 3\r\n"));
}

#[test]
fn long_lines_are_folded_at_75_bytes_between_characters() {
    let mut cal = Calendar::default();
    let mut ev = Event::new("fold", Time::date(Date::new(2026, 1, 1).unwrap()));
    ev.summary = "Tiếng Việt có dấu, ".repeat(20);
    ev.description = "x".repeat(500);
    cal.events.push(ev);
    let text = stable(&cal);
    for line in text.split("\r\n") {
        assert!(line.len() <= 75, "{} bytes", line.len());
    }
    assert!(text.split("\r\n").filter(|l| l.starts_with(' ')).count() > 8);
}

#[test]
fn unfolding_accepts_tabs_bare_newlines_and_folds_inside_a_character() {
    // "é" is two bytes; a writer that folds by bytes may cut between them
    let mut data = b"BEGIN:VCALENDAR\nBEGIN:VEVENT\nUID:1\nDTSTART:2026\n 1224\nSUMMARY:caf\xC3\r\n \xA9 au\n\tlait\nEND:VEVENT\nEND:VCALENDAR".to_vec();
    let cal = parse(&data).unwrap();
    assert_eq!(cal.events[0].summary, "café aulait");
    assert_eq!(cal.events[0].start, Time::date(Date::new(2026, 12, 24).unwrap()));
    // a byte-order mark in front is skipped
    data.splice(0..0, *b"\xEF\xBB\xBF");
    assert_eq!(parse(&data).unwrap(), cal);
}

#[test]
fn repeat_rules() {
    let rule = |text: &str| {
        one(&format!("UID:1\r\nDTSTART:20261224T090000\r\nRRULE:{text}\r\n"))
            .1
            .rule
            .map(|r| *r)
    };
    assert_eq!(rule("FREQ=DAILY"), Some(Rule::every(Freq::Daily)));
    let r = rule("FREQ=WEEKLY;INTERVAL=2;COUNT=8;WKST=SU;BYDAY=TU,TH").unwrap();
    assert_eq!(
        (r.freq, r.interval, r.count, r.week_start),
        (Freq::Weekly, 2, Some(8), Weekday::Sun)
    );
    assert_eq!(r.by_day, [(0, Weekday::Tue), (0, Weekday::Thu)]);
    let r = rule("freq=monthly;byday=1FR,-1SU,+2MO;until=19971224T000000Z").unwrap();
    assert_eq!(r.by_day, [(1, Weekday::Fri), (-1, Weekday::Sun), (2, Weekday::Mon)]);
    assert_eq!(r.until, Some(Time::utc(dt(1997, 12, 24, 0, 0))));
    let r = rule("FREQ=YEARLY;BYMONTH=6,7;BYMONTHDAY=1,-1;UNTIL=20301231").unwrap();
    assert_eq!((r.by_month.clone(), r.by_month_day.clone()), (vec![6, 7], vec![1, -1]));
    assert!(r.until.unwrap().is_date());

    // every accepted rule is written so that it reads back the same
    for text in [
        "FREQ=DAILY",
        "FREQ=WEEKLY;INTERVAL=2;COUNT=8;BYDAY=TU,TH;WKST=SU",
        "FREQ=MONTHLY;UNTIL=19971224T000000Z;BYDAY=1FR,-1SU",
        "FREQ=YEARLY;UNTIL=20301231;BYMONTH=6,7;BYMONTHDAY=1,-1",
    ] {
        let (cal, _) = one(&format!("UID:1\r\nDTSTART:20261224T090000\r\nRRULE:{text}\r\n"));
        assert!(stable(&cal).contains(&format!("RRULE:{text}\r\n")), "{text}");
    }
}

#[test]
fn rules_outside_the_subset_are_kept_as_text() {
    for text in [
        "FREQ=HOURLY;INTERVAL=3",
        "FREQ=MONTHLY;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-1",
        "FREQ=YEARLY;BYWEEKNO=20;BYDAY=MO",
        "FREQ=YEARLY;BYYEARDAY=1,100,200",
        "INTERVAL=2",
        "FREQ=DAILY;INTERVAL=0",
        "FREQ=DAILY;COUNT=0",
        "FREQ=DAILY;COUNT=-1",
        "FREQ=WEEKLY;BYDAY=XX",
        "FREQ=WEEKLY;BYDAY=é",
        "FREQ=MONTHLY;BYDAY=0MO",
        "FREQ=MONTHLY;BYMONTHDAY=0",
        "FREQ=MONTHLY;BYMONTHDAY=32",
        "FREQ=YEARLY;BYMONTH=13",
        "FREQ=DAILY;UNTIL=tomorrow",
        "FREQ",
        "",
    ] {
        let (cal, ev) = one(&format!("UID:1\r\nDTSTART:20261224T090000\r\nRRULE:{text}\r\n"));
        assert!(ev.rule.is_none(), "{text}");
        assert!(ev.has_foreign_rule(), "{text}");
        assert!(stable(&cal).contains(&format!("RRULE:{text}\r\n")), "{text}");
    }
    // a list that is too long is not a reason to allocate without bound
    let long = format!("FREQ=YEARLY;BYMONTHDAY={}", vec!["1"; 500].join(","));
    assert!(one(&format!("UID:1\r\nDTSTART:20261224\r\nRRULE:{long}\r\n"))
        .1
        .rule
        .is_none());
    assert!(!one("UID:1\r\nDTSTART:20261224\r\n").1.has_foreign_rule());
}

#[test]
fn removed_dates_and_replaced_occurrences() {
    let (cal, ev) = one(
        "UID:1\r\nDTSTART;TZID=Europe/Paris:20260105T090000\r\nRRULE:FREQ=WEEKLY\r\n\
         EXDATE;TZID=Europe/Paris:20260112T090000,20260119T090000\r\nEXDATE:20260202T080000Z\r\nEXDATE;VALUE=DATE:20260209\r\n",
    );
    let x = &ev.more().exdates;
    assert_eq!(x.len(), 4);
    assert_eq!(
        (x[0].zone, x[1].at, x[2].zone, x[3].zone),
        (Zone::Tzid(0), dt(2026, 1, 19, 9, 0), Zone::Utc, Zone::Date)
    );
    assert_eq!(stable(&cal).matches("EXDATE").count(), 4);

    let (cal, ev) = one("UID:1\r\nRECURRENCE-ID;RANGE=THISANDFUTURE:20260112T090000Z\r\nDTSTART:20260112T100000Z\r\n");
    assert_eq!(ev.more().recurrence_id, Some(Time::utc(dt(2026, 1, 12, 9, 0))));
    assert!(stable(&cal).contains("RECURRENCE-ID;RANGE=THISANDFUTURE:20260112T090000Z\r\n"));
}

#[test]
fn display_alarms_are_read_and_other_alarms_kept() {
    let (cal, ev) = one(
        "UID:1\r\nDTSTART:20261224T090000\r\nSUMMARY:Dentist\r\n\
         BEGIN:VALARM\r\nACTION:DISPLAY\r\nTRIGGER:-PT15M\r\nDESCRIPTION:Leave now\r\nX-WR-ALARMUID:77\r\nEND:VALARM\r\n\
         BEGIN:VALARM\r\nTRIGGER;RELATED=START;VALUE=DURATION:-P1D\r\nACTION:DISPLAY\r\nEND:VALARM\r\n\
         BEGIN:VALARM\r\nACTION:AUDIO\r\nTRIGGER:-PT5M\r\nATTACH:ftp://example.com/s.aud\r\nEND:VALARM\r\n\
         BEGIN:VALARM\r\nACTION:DISPLAY\r\nTRIGGER;RELATED=END:-PT5M\r\nDESCRIPTION:x\r\nEND:VALARM\r\n\
         BEGIN:VALARM\r\nACTION:DISPLAY\r\nTRIGGER;VALUE=DATE-TIME:20261224T080000Z\r\nDESCRIPTION:x\r\nEND:VALARM\r\n",
    );
    let more = ev.more();
    assert_eq!(more.alarms.len(), 2);
    assert_eq!(
        more.alarms[0],
        Alarm {
            trigger: -900,
            description: "Leave now".into(),
            lines: vec!["X-WR-ALARMUID:77".into()]
        }
    );
    assert_eq!(
        (more.alarms[1].trigger, more.alarms[1].description.as_str()),
        (-86_400, "")
    );
    assert_eq!(more.lines.iter().filter(|l| *l == "BEGIN:VALARM").count(), 3);
    assert!(more.lines.contains(&"TRIGGER;RELATED=END:-PT5M".to_string()));
    let text = write(&cal);
    assert_eq!(text.matches("BEGIN:VALARM").count(), 5);
    assert_eq!(text.matches("END:VALARM").count(), 5);
    assert!(text.contains("TRIGGER:-PT15M\r\nDESCRIPTION:Leave now\r\nX-WR-ALARMUID:77\r\n"));
    // an alarm without a description is written with the event's title, as the format requires one
    assert!(text.contains("TRIGGER:-P1D\r\nDESCRIPTION:Dentist\r\n"));
    let again = parse(text.as_bytes()).unwrap();
    assert_eq!(again.events[0].more().alarms.len(), 2);
    assert_eq!(write(&again), text);
}

/// A file as other programs write them: a time-zone definition, a task, properties and parameters this crate
/// does not interpret.
const FOREIGN: &str = "BEGIN:VCALENDAR\r\n\
PRODID:-//Other Corp//Other Calendar 70.9054//EN\r\n\
VERSION:2.0\r\n\
CALSCALE:GREGORIAN\r\n\
METHOD:PUBLISH\r\n\
X-WR-CALNAME:Work\r\n\
X-WR-TIMEZONE:Europe/Berlin\r\n\
BEGIN:VTIMEZONE\r\n\
TZID:Europe/Berlin\r\n\
BEGIN:DAYLIGHT\r\n\
TZOFFSETFROM:+0100\r\n\
TZOFFSETTO:+0200\r\n\
TZNAME:CEST\r\n\
DTSTART:19700329T020000\r\n\
RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=-1SU\r\n\
END:DAYLIGHT\r\n\
BEGIN:STANDARD\r\n\
TZOFFSETFROM:+0200\r\n\
TZOFFSETTO:+0100\r\n\
TZNAME:CET\r\n\
DTSTART:19701025T030000\r\n\
RRULE:FREQ=YEARLY;BYMONTH=10;BYDAY=-1SU\r\n\
END:STANDARD\r\n\
END:VTIMEZONE\r\n\
BEGIN:VEVENT\r\n\
DTSTART;TZID=Europe/Berlin:20260302T100000\r\n\
DTEND;TZID=Europe/Berlin:20260302T110000\r\n\
RRULE:FREQ=WEEKLY;BYDAY=MO,WE\r\n\
EXDATE;TZID=Europe/Berlin:20260309T100000\r\n\
DTSTAMP:20260301T120000Z\r\n\
UID:0123456789abcdef@example.com\r\n\
ORGANIZER;CN=\"Doe; Jane: Dr\":mailto:organizer@example.com\r\n\
ATTENDEE;CUTYPE=INDIVIDUAL;ROLE=REQ-PARTICIPANT;PARTSTAT=ACCEPTED;CN=First \r\n\
\x20Attendee;X-NUM-GUESTS=0:mailto:first@example.com\r\n\
CREATED:20260201T080000Z\r\n\
DESCRIPTION;ALTREP=\"cid:part1@example.com\":Agenda:\\n1. Review\\, 2. Plan\r\n\
LAST-MODIFIED:20260301T120000Z\r\n\
LOCATION;LANGUAGE=de:Raum 4\\; 2. Etage\r\n\
SEQUENCE:3\r\n\
STATUS:CONFIRMED\r\n\
SUMMARY;LANGUAGE=de:Wochenplanung\r\n\
TRANSP:OPAQUE\r\n\
CATEGORIES:MEETING,PLANNING\r\n\
RDATE;TZID=Europe/Berlin:20260306T100000\r\n\
X-APPLE-TRAVEL-ADVISORY-BEHAVIOR:AUTOMATIC\r\n\
BEGIN:VALARM\r\n\
ACTION:EMAIL\r\n\
TRIGGER:-PT30M\r\n\
SUMMARY:Reminder\r\n\
DESCRIPTION:Wochenplanung\r\n\
ATTENDEE:mailto:first@example.com\r\n\
END:VALARM\r\n\
BEGIN:VALARM\r\n\
ACTION:DISPLAY\r\n\
DESCRIPTION:This is an event reminder\r\n\
TRIGGER:-P0DT0H10M0S\r\n\
END:VALARM\r\n\
END:VEVENT\r\n\
BEGIN:VTODO\r\n\
UID:todo-1@example.com\r\n\
DTSTAMP:20260301T120000Z\r\n\
DUE;VALUE=DATE:20260401\r\n\
SUMMARY:File the report\r\n\
END:VTODO\r\n\
BEGIN:VEVENT\r\n\
UID:holiday-1@example.com\r\n\
DTSTAMP:20260301T120000Z\r\n\
DTSTART;VALUE=DATE:20260501\r\n\
DTEND;VALUE=DATE:20260502\r\n\
SUMMARY:Tag der Arbeit\r\n\
RRULE:FREQ=YEARLY\r\n\
TRANSP:TRANSPARENT\r\n\
END:VEVENT\r\n\
END:VCALENDAR\r\n";

/// The logical lines of a file, sorted: what must survive a round trip, wherever it is written.
fn logical_lines(text: &str) -> Vec<String> {
    let mut lines: Vec<String> = text
        .replace("\r\n ", "")
        .split("\r\n")
        .filter(|l| !l.is_empty())
        .map(str::to_string)
        .collect();
    lines.sort();
    lines
}

#[test]
fn a_foreign_file_survives_a_round_trip() {
    let cal = parse(FOREIGN.as_bytes()).unwrap();
    assert_eq!(cal.events.len(), 2);
    assert_eq!(cal.prop("X-WR-CALNAME"), Some("Work"));
    assert_eq!(cal.tzids, ["Europe/Berlin"]);
    let ev = &cal.events[0];
    assert_eq!(ev.summary, "Wochenplanung");
    assert_eq!(ev.location, "Raum 4; 2. Etage");
    assert_eq!(ev.description, "Agenda:\n1. Review, 2. Plan");
    assert_eq!(ev.rule.as_ref().unwrap().by_day.len(), 2);
    assert_eq!(ev.more().alarms.len(), 1);
    assert_eq!(ev.more().alarms[0].trigger, -600);
    assert!(cal.events[1].all_day());

    let text = stable(&cal);
    // every logical line of the original is in the output; the order of an event's lines may differ
    let (before, after) = (logical_lines(FOREIGN), logical_lines(&text));
    let missing: Vec<&String> = before.iter().filter(|l| !after.contains(l)).collect();
    // the one line that is rewritten in a normal form
    assert_eq!(missing, ["TRIGGER:-P0DT0H10M0S"]);
    assert!(after.contains(&"TRIGGER:-PT10M".to_string()));
    assert_eq!(before.len(), after.len());
}

#[test]
fn an_event_made_in_code_is_written_in_full() {
    let mut cal = Calendar::default();
    let mut ev = Event::new("made-1", Time::floating(dt(2026, 12, 24, 9, 0)));
    ev.end = Some(Time::floating(dt(2026, 12, 24, 10, 0)));
    ev.stamp = Some(Time::utc(dt(2026, 12, 24, 7, 0)));
    ev.summary = "Review; part 1".into();
    ev.rule = Some(Box::new(Rule {
        interval: 2,
        by_day: vec![(0, Weekday::Mon), (0, Weekday::Fri)],
        ..Rule::every(Freq::Weekly)
    }));
    ev.more_mut().alarms.push(Alarm {
        trigger: -900,
        ..Default::default()
    });
    ev.more_mut().exdates.push(Time::floating(dt(2026, 12, 28, 9, 0)));
    cal.events.push(ev);
    assert_eq!(
        write(&cal),
        "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//MeoOS//Calendar//EN\r\nBEGIN:VEVENT\r\nUID:made-1\r\n\
         DTSTAMP:20261224T070000Z\r\nDTSTART:20261224T090000\r\nDTEND:20261224T100000\r\n\
         RRULE:FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,FR\r\nEXDATE:20261228T090000\r\nSUMMARY:Review\\; part 1\r\n\
         BEGIN:VALARM\r\nACTION:DISPLAY\r\nTRIGGER:-PT15M\r\nDESCRIPTION:Review\\; part 1\r\nEND:VALARM\r\n\
         END:VEVENT\r\nEND:VCALENDAR\r\n"
    );
    // a time in a zone the calendar does not list is written as a plain wall-clock time
    cal.events[0].start.zone = Zone::Tzid(9);
    assert!(write(&cal).contains("DTSTART:20261224T090000\r\n"));
}

#[test]
fn files_that_are_refused() {
    assert_eq!(parse(b""), Err(Error::NotCalendar));
    assert_eq!(parse(b"hello\nworld\n"), Err(Error::NotCalendar));
    assert_eq!(
        parse(b"BEGIN:VEVENT\nDTSTART:20260101\nEND:VEVENT\n"),
        Err(Error::NotCalendar)
    );
    assert_eq!(
        parse(b"BEGIN:VCALENDAR\nX:\xFF\xFE\nEND:VCALENDAR\n"),
        Err(Error::NotText)
    );
    let mut big = b"BEGIN:VCALENDAR\n".to_vec();
    big.resize(MAX_FILE_BYTES + 1, b'\n');
    assert_eq!(parse(&big), Err(Error::TooLarge));
    big.truncate(MAX_FILE_BYTES);
    assert!(parse(&big).is_ok());
    for e in [Error::TooLarge, Error::NotText, Error::NotCalendar] {
        assert!(!e.message().is_empty());
    }
}

#[test]
fn damaged_events_are_kept_as_text_not_dropped() {
    // no start, a start that is not a date, a month 13: none can be shown, all are written back
    for body in [
        "UID:1\r\nSUMMARY:x\r\n",
        "UID:1\r\nDTSTART:soon\r\n",
        "UID:1\r\nDTSTART:20261301\r\n",
        "UID:1\r\nDTSTART:20260230T100000\r\n",
    ] {
        let cal = parse(wrap(body).as_bytes()).unwrap();
        assert!(cal.events.is_empty(), "{body}");
        let text = stable(&cal);
        for line in body.split("\r\n") {
            assert!(text.contains(line));
        }
        assert_eq!(text.matches("BEGIN:VEVENT").count(), 1);
    }
    // unusable values of other fields are kept as lines and the event is still read
    let (cal, ev) = one("UID:1\r\nDTSTART:20261224T250000\r\nDTSTART:20261224T090000\r\nDTEND:later\r\nEXDATE:20260101,never\r\nSUMMARY:first\r\nSUMMARY:second\r\nno colon here\r\n");
    assert_eq!(
        (ev.start.at, ev.end, ev.summary.as_str()),
        (dt(2026, 12, 24, 9, 0), None, "first")
    );
    assert_eq!(
        ev.more().lines,
        [
            "DTSTART:20261224T250000",
            "DTEND:later",
            "EXDATE:20260101,never",
            "SUMMARY:second",
            "no colon here"
        ]
    );
    stable(&cal);
    // the end before the start: no negative length
    let (_, ev) = one("UID:1\r\nDTSTART:20261224T090000\r\nDTEND:20261223T090000\r\n");
    assert_eq!(ev.duration_secs(), 0);
}

#[test]
fn a_file_cut_off_anywhere_reads_and_stays_readable() {
    let full = FOREIGN.as_bytes();
    let complete = parse(full).unwrap().events.len();
    for cut in 0..full.len() {
        let Ok(cal) = parse(&full[..cut]) else { continue };
        assert!(cal.events.len() <= complete);
        let text = write(&cal);
        let again = parse(text.as_bytes()).unwrap();
        assert_eq!(again.events.len(), cal.events.len(), "cut at {cut}");
        assert_eq!(write(&again), text, "cut at {cut}");
    }
}

#[test]
fn a_kept_line_never_starts_with_a_blank() {
    // a continuation of an empty line: written back as it is, it would join the line before it
    let (cal, ev) = one("UID:1\r\nDTSTART:20260101\r\nX-A:one\r\n\r\n  X-B:two\r\n\t\r\n");
    assert_eq!(ev.more().lines, ["X-A:one", "X-B:two"]);
    stable(&cal);
}

#[test]
fn stray_and_nested_markers() {
    // END lines that close nothing, an alarm without its END, a component inside an alarm, two calendars
    let text = "END:VEVENT\nBEGIN:VCALENDAR\nEND:VTODO\nBEGIN:VEVENT\nUID:1\nDTSTART:20260101\nEND:VALARM\n\
                BEGIN:VALARM\nACTION:DISPLAY\nTRIGGER:-PT5M\nEND:VEVENT\n\
                BEGIN:VEVENT\nUID:2\nDTSTART:20260102\nBEGIN:VALARM\nACTION:DISPLAY\nBEGIN:X-INNER\nA:1\nEND:X-INNER\nTRIGGER:-PT5M\nEND:VALARM\nEND:VEVENT\n\
                BEGIN:VEVENT\nUID:3\nDTSTART:20260103\nBEGIN:VALARM\nACTION:AUDIO\nEND:VCALENDAR\n\
                junk\nBEGIN:VCALENDAR\nX-SECOND:1\nBEGIN:VEVENT\nUID:4\nDTSTART:20260104\nEND:VEVENT\nEND:VCALENDAR\n";
    let cal = parse(text.as_bytes()).unwrap();
    let uids: Vec<&str> = cal.events.iter().map(|e| e.uid.as_str()).collect();
    assert_eq!(uids, ["1", "2", "3", "4"]);
    assert_eq!(cal.events[0].more().alarms.len(), 1);
    assert!(cal.events[1].more().alarms.is_empty());
    assert_eq!(cal.events[1].more().lines.len(), 7);
    assert_eq!(
        cal.events[2].more().lines,
        ["BEGIN:VALARM", "ACTION:AUDIO", "END:VALARM"]
    );
    assert!(cal.props.is_empty());
    stable(&cal);
}

/// A small deterministic generator (xorshift), so that a failure can be repeated.
struct Rng(u64);

impl Rng {
    fn next(&mut self, below: usize) -> usize {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 % below.max(1) as u64) as usize
    }
}

#[test]
fn random_damage_never_panics_and_output_is_stable() {
    const PIECES: [&[u8]; 14] = [
        b"BEGIN:",
        b"END:",
        b"VEVENT\r\n",
        b"VALARM\r\n",
        b"VCALENDAR\r\n",
        b"\r\n ",
        b"\n",
        b":",
        b";",
        b"\"",
        b"\\",
        b"RRULE:FREQ=DAILY;COUNT=",
        b"DTSTART:",
        b"\xC3",
    ];
    let mut rng = Rng(0x9E37_79B9_7F4A_7C15);
    let (mut read, mut refused) = (0, 0);
    for _ in 0..4000 {
        let mut data = FOREIGN.as_bytes().to_vec();
        for _ in 0..1 + rng.next(6) {
            if data.is_empty() {
                break;
            }
            let at = rng.next(data.len());
            match rng.next(5) {
                0 => data[at] = rng.next(256) as u8,
                1 => drop(data.drain(at..(at + rng.next(80)).min(data.len()))),
                2 => drop(data.splice(at..at, PIECES[rng.next(PIECES.len())].iter().copied())),
                3 => {
                    // move a block of text somewhere else
                    let block: Vec<u8> = data.drain(at..(at + rng.next(200)).min(data.len())).collect();
                    let to = rng.next(data.len());
                    drop(data.splice(to..to, block));
                }
                _ => data.truncate(at),
            }
        }
        let Ok(cal) = parse(&data) else {
            refused += 1;
            continue;
        };
        read += 1;
        let text = write(&cal);
        let again = parse(text.as_bytes()).expect("own output must be readable");
        assert_eq!(again.events.len(), cal.events.len());
        assert_eq!(write(&again), text);
    }
    assert!(read > 2000 && refused > 0, "read {read}, refused {refused}");
}
