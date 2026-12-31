//! Tests of the reminder search and of the boundary to the alarm backend.

use calcore::date::{Date, DateTime};
use calcore::event::{Alarm, Event, Freq, Rule, Time};
use calcore::reminder::{alarm_key, parse_alarm_key, uid_hash, upcoming, Reminder};

fn at(y: u16, m: u8, d: u8, h: u8, mi: u8) -> DateTime {
    DateTime::new(Date::new(y, m, d).unwrap(), h, mi, 0).unwrap()
}

/// An event at a local wall-clock time with one reminder `before` seconds ahead of it.
fn event(uid: &str, start: DateTime, before: i32) -> Event {
    let mut ev = Event::new(uid, Time::floating(start));
    ev.more_mut().alarms.push(Alarm {
        trigger: -before,
        ..Default::default()
    });
    ev
}

const UTC7: i32 = 7 * 3600;

fn next_reminder(events: &[Event], after: i64, utc_offset: i32) -> Option<Reminder> {
    upcoming(events, after, utc_offset, 1).first().copied()
}

#[test]
fn the_earliest_reminder_wins_and_is_in_utc() {
    let events = [
        event("late", at(2026, 12, 24, 15, 0), 600),
        event("early", at(2026, 12, 24, 9, 0), 900),
        Event::new("no alarm", Time::floating(at(2026, 12, 24, 8, 0))),
    ];
    let now = at(2026, 12, 24, 0, 0).to_secs(); // UTC: 07:00 local
    let r = next_reminder(&events, now, UTC7).unwrap();
    // 09:00 local is 02:00 UTC; fifteen minutes before that
    assert_eq!(
        r,
        Reminder {
            at: at(2026, 12, 24, 1, 45).to_secs(),
            event: 1,
            start: at(2026, 12, 24, 9, 0).to_secs()
        }
    );
    // a reminder is due strictly after the moment asked about: asking again at its own time moves on
    let r = next_reminder(&events, r.at, UTC7).unwrap();
    assert_eq!((r.event, r.at), (0, at(2026, 12, 24, 7, 50).to_secs()));
    assert_eq!(next_reminder(&events, r.at, UTC7), None);
    assert_eq!(next_reminder(&[], now, UTC7), None);
    assert_eq!(next_reminder(&events[2..], now, UTC7), None);
}

#[test]
fn repeating_events_remind_for_every_occurrence_left() {
    let mut ev = event("daily", at(2026, 1, 5, 9, 0), 300);
    ev.rule = Some(Box::new(Rule {
        count: Some(3),
        ..Rule::every(Freq::Daily)
    }));
    ev.more_mut().exdates.push(Time::floating(at(2026, 1, 6, 9, 0)));
    let events = [ev];
    let mut now = 0;
    let mut seen = Vec::new();
    while let Some(r) = next_reminder(&events, now, 0) {
        seen.push(r.at);
        now = r.at;
    }
    // January 6 was removed from the series
    assert_eq!(seen, [at(2026, 1, 5, 8, 55).to_secs(), at(2026, 1, 7, 8, 55).to_secs()]);
}

#[test]
fn several_alarms_whole_days_and_utc_events() {
    // a whole-day event with a reminder at 09:00 on the day (trigger +9 h) and one the evening before
    let mut day = Event::new("day", Time::date(Date::new(2026, 5, 1).unwrap()));
    day.more_mut().alarms.push(Alarm {
        trigger: 9 * 3600,
        ..Default::default()
    });
    day.more_mut().alarms.push(Alarm {
        trigger: -4 * 3600,
        ..Default::default()
    });
    let mut call = Event::new("call", Time::utc(at(2026, 5, 1, 12, 0)));
    call.more_mut().alarms.push(Alarm {
        trigger: 0,
        ..Default::default()
    });
    let events = [day, call];
    let mut now = at(2026, 4, 1, 0, 0).to_secs();
    let mut seen = Vec::new();
    while let Some(r) = next_reminder(&events, now, UTC7) {
        seen.push((r.event, r.at));
        now = r.at;
    }
    assert_eq!(
        seen,
        [
            (0, at(2026, 4, 30, 13, 0).to_secs()), // 20:00 local the evening before
            (0, at(2026, 5, 1, 2, 0).to_secs()),   // 09:00 local
            (1, at(2026, 5, 1, 12, 0).to_secs()),  // a UTC event does not move with the offset
        ]
    );
}

#[test]
fn upcoming_reminders_fill_a_table_earliest_first() {
    let mut daily = event("daily", at(2026, 1, 5, 9, 0), 0);
    daily.rule = Some(Box::new(Rule::every(Freq::Daily)));
    let once = event("once", at(2026, 1, 6, 8, 0), 0);
    let events = [daily, once];
    let now = at(2026, 1, 5, 9, 0).to_secs();
    let got = upcoming(&events, now, 0, 4);
    let seen: Vec<(usize, i64)> = got.iter().map(|r| (r.event, r.at)).collect();
    assert_eq!(
        seen,
        [
            (1, at(2026, 1, 6, 8, 0).to_secs()),
            (0, at(2026, 1, 6, 9, 0).to_secs()),
            (0, at(2026, 1, 7, 9, 0).to_secs()),
            (0, at(2026, 1, 8, 9, 0).to_secs())
        ]
    );
    assert_eq!(upcoming(&events, now, 0, 0), []);
    assert_eq!(upcoming(&[], now, 0, 16), []);
}

#[test]
fn alarm_keys() {
    let start = at(2026, 12, 24, 9, 30).to_secs();
    let key = alarm_key("uid@example", start);
    assert_eq!(key.len(), 24);
    assert!(
        key.ends_with("-2026-12-24-0930")
            && key
                .bytes()
                .all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'-')
    );
    assert_eq!(parse_alarm_key(&key), Some((uid_hash("uid@example"), start)));
    for bad in [
        "",
        "timer",
        "zzzzzzzz-2026-12-24-0930",
        "0123456é-2026-12-24-093",
        "01234567-2026-13-24-0930",
    ] {
        assert_eq!(parse_alarm_key(bad), None, "{bad}");
    }
}
