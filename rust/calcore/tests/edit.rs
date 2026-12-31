//! Tests of deleting, editing and importing, with the three scopes of a repeating event.

use calcore::date::{Date, DateTime, DAY};
use calcore::edit::{apply, delete, make_standalone, move_into, take_with_uid, Draft, Scope};
use calcore::event::{Calendar, Freq, Rule, Time, Zone};
use calcore::ical::parse;
use calcore::ical_write::write;
use calcore::recur::Series;

fn secs(m: u8, d: u8, h: u8) -> i64 {
    DateTime::new(Date::new(2026, m, d).unwrap(), h, 0, 0)
        .unwrap()
        .to_secs()
}

fn at(m: u8, d: u8, h: u8) -> Time {
    Time::floating(DateTime::from_secs(secs(m, d, h)))
}

fn calendar(body: &str) -> Calendar {
    parse(format!("BEGIN:VCALENDAR\r\n{body}END:VCALENDAR\r\n").as_bytes()).unwrap()
}

/// A meeting every Monday at 09:00, January 5 to February 2.
fn weekly(extra: &str) -> Calendar {
    calendar(&format!(
        "BEGIN:VEVENT\r\nUID:s\r\nDTSTART:20260105T090000\r\nDTEND:20260105T100000\r\nSUMMARY:Sync\r\nRRULE:FREQ=WEEKLY{extra}\r\n\
         BEGIN:VALARM\r\nACTION:DISPLAY\r\nTRIGGER:-PT5M\r\nEND:VALARM\r\nEND:VEVENT\r\n"
    ))
}

/// Every occurrence of the first quarter as (start, title), after a write and a read.
fn seen(cal: &Calendar) -> Vec<(i64, String)> {
    let cal = parse(write(cal).as_bytes()).unwrap();
    let mut out = Vec::new();
    Series::new(&cal.events, 0).occurrences(secs(1, 1, 0), secs(4, 1, 0), 100, &mut out);
    out.iter()
        .map(|o| (o.start, cal.events[o.event].summary.clone()))
        .collect()
}

fn mondays(days: &[(u8, u8)], title: &str) -> Vec<(i64, String)> {
    days.iter().map(|&(m, d)| (secs(m, d, 9), title.to_string())).collect()
}

fn draft(start: Time, end: Time, title: &str, rule: Option<Rule>) -> Draft {
    Draft {
        summary: title.into(),
        location: String::new(),
        description: String::new(),
        start,
        end,
        rule,
        reminder: Some(-300),
    }
}

#[test]
fn delete_one_following_and_all() {
    let all = [(1, 5), (1, 12), (1, 19), (1, 26), (2, 2)];
    for extra in [";COUNT=5", ";UNTIL=20260202T090000"] {
        let mut cal = weekly(extra);
        assert_eq!(seen(&cal), mondays(&all, "Sync"));
        delete(&mut cal.events, 0, secs(1, 19, 9), Scope::One, 0);
        assert_eq!(
            seen(&cal),
            mondays(&[(1, 5), (1, 12), (1, 26), (2, 2)], "Sync"),
            "{extra}"
        );
        delete(&mut cal.events, 0, secs(1, 26, 9), Scope::Following, 0);
        assert_eq!(seen(&cal), mondays(&[(1, 5), (1, 12)], "Sync"), "{extra}");
        delete(&mut cal.events, 0, secs(1, 12, 9), Scope::All, 0);
        assert!(cal.events.is_empty());
    }
    // "this and later" from the first occurrence is the whole series
    let mut cal = weekly("");
    delete(&mut cal.events, 0, secs(1, 5, 9), Scope::Following, 0);
    assert!(cal.events.is_empty());
    // a single event is deleted whatever the scope says, and a bad index does nothing
    let mut cal = calendar("BEGIN:VEVENT\r\nUID:1\r\nDTSTART:20260105T090000\r\nEND:VEVENT\r\n");
    delete(&mut cal.events, 7, 0, Scope::All, 0);
    delete(&mut cal.events, 0, secs(1, 5, 9), Scope::One, 0);
    assert!(cal.events.is_empty());
}

#[test]
fn until_keeps_the_kind_of_the_series_for_utc_and_named_zones() {
    for (start, expect) in [
        ("DTSTART:20260105T020000Z", "UNTIL=20260119T015959Z"),
        ("DTSTART;TZID=Asia/Bangkok:20260105T090000", "UNTIL=20260119T015959Z"),
    ] {
        let mut cal = calendar(&format!(
            "BEGIN:VEVENT\r\nUID:z\r\n{start}\r\nRRULE:FREQ=WEEKLY\r\nEND:VEVENT\r\n"
        ));
        let original = cal.events[0].start.at.to_secs() + 14 * DAY;
        delete(&mut cal.events, 0, original, Scope::Following, 7 * 3600);
        assert!(write(&cal).contains(expect), "{}", write(&cal));
        let mut out = Vec::new();
        Series::new(&cal.events, 7 * 3600).occurrences(secs(1, 1, 0), secs(3, 1, 0), 100, &mut out);
        assert_eq!(out.len(), 2);
    }
}

#[test]
fn change_one_occurrence_then_the_series() {
    let mut cal = weekly(";COUNT=5");
    // the meeting of January 19 moves to the next day and is renamed
    let d = draft(
        at(1, 20, 14),
        at(1, 20, 15),
        "Review",
        cal.events[0].rule.as_deref().cloned(),
    );
    let new = apply(
        &mut cal.events,
        Some((0, secs(1, 19, 9))),
        Scope::One,
        &d,
        "unused",
        None,
        0,
    );
    assert_eq!((new, cal.events.len()), (1, 2));
    assert!(cal.events[1].rule.is_none() && cal.events[1].uid == "s");
    let mut expected = mondays(&[(1, 5), (1, 12)], "Sync");
    expected.push((secs(1, 20, 14), "Review".into()));
    expected.extend(mondays(&[(1, 26), (2, 2)], "Sync"));
    assert_eq!(seen(&cal), expected);
    // editing that replaced occurrence again changes it alone, without a question
    let d = draft(at(1, 20, 16), at(1, 20, 17), "Review 2", None);
    apply(
        &mut cal.events,
        Some((1, secs(1, 19, 9))),
        Scope::All,
        &d,
        "unused",
        None,
        0,
    );
    assert_eq!(cal.events.len(), 2);
    assert!(write(&cal).contains("RECURRENCE-ID:20260119T090000\r\n"));
    // deleting it removes the date from the series too
    delete(&mut cal.events, 1, secs(1, 19, 9), Scope::One, 0);
    assert_eq!(seen(&cal), mondays(&[(1, 5), (1, 12), (1, 26), (2, 2)], "Sync"));
    // moving the whole series an hour later takes the removed date along
    let rule = cal.events[0].rule.as_deref().cloned();
    let d = draft(at(1, 26, 10), at(1, 26, 11), "Sync", rule);
    apply(
        &mut cal.events,
        Some((0, secs(1, 26, 9))),
        Scope::All,
        &d,
        "unused",
        None,
        0,
    );
    let got: Vec<i64> = seen(&cal).iter().map(|x| x.0).collect();
    assert_eq!(got, [secs(1, 5, 10), secs(1, 12, 10), secs(1, 26, 10), secs(2, 2, 10)]);
}

#[test]
fn change_this_and_later() {
    let mut cal = weekly(";COUNT=5");
    // one later occurrence was already renamed, one removed
    let d = draft(at(1, 26, 9), at(1, 26, 10), "Special", None);
    apply(
        &mut cal.events,
        Some((0, secs(1, 26, 9))),
        Scope::One,
        &d,
        "unused",
        None,
        0,
    );
    delete(&mut cal.events, 0, secs(2, 2, 9), Scope::One, 0);
    let rule = cal.events[0].rule.as_deref().cloned();
    let d = draft(at(1, 19, 11), at(1, 19, 12), "Late sync", rule);
    let new = apply(
        &mut cal.events,
        Some((0, secs(1, 19, 9))),
        Scope::Following,
        &d,
        "s-2",
        Some(Time::utc(DateTime::from_secs(0))),
        0,
    );
    assert_eq!(cal.events[new].uid, "s-2");
    assert_eq!(cal.events[new].rule.as_ref().unwrap().count, Some(3));
    assert_eq!(cal.events[0].rule.as_ref().unwrap().count, Some(2));
    let mut expected = mondays(&[(1, 5), (1, 12)], "Sync");
    expected.push((secs(1, 19, 11), "Late sync".into()));
    // the renamed occurrence keeps its own title and stays the replacement of its date
    expected.push((secs(1, 26, 9), "Special".into()));
    assert_eq!(seen(&cal), expected);
}

#[test]
fn new_events_reminders_and_whole_days() {
    let mut cal = Calendar::default();
    let day = |d| Time::date(Date::new(2026, 3, d).unwrap());
    let mut d = draft(day(3), day(5), "Trip", Some(Rule::every(Freq::Yearly)));
    d.reminder = Some(-86_400);
    let i = apply(
        &mut cal.events,
        None,
        Scope::All,
        &d,
        "n1",
        Some(Time::utc(DateTime::from_secs(0))),
        0,
    );
    assert_eq!(cal.events[i].duration_secs(), 2 * DAY);
    assert_eq!(cal.events[i].more().alarms[0].trigger, -86_400);
    assert!(write(&cal).contains("DTSTART;VALUE=DATE:20260303\r\nDTEND;VALUE=DATE:20260305\r\nRRULE:FREQ=YEARLY\r\n"));
    // saving without a reminder removes it
    d.reminder = None;
    apply(
        &mut cal.events,
        Some((0, day(3).at.to_secs())),
        Scope::All,
        &d,
        "unused",
        None,
        0,
    );
    assert!(cal.events[0].more().alarms.is_empty());
}

#[test]
fn moving_between_calendars_keeps_zones_and_the_series_together() {
    let mut from = calendar(
        "BEGIN:VEVENT\r\nUID:z\r\nDTSTART;TZID=Europe/Paris:20260105T090000\r\nRRULE:FREQ=DAILY;COUNT=3\r\nEND:VEVENT\r\n\
         BEGIN:VEVENT\r\nUID:z\r\nRECURRENCE-ID;TZID=Europe/Paris:20260106T090000\r\nDTSTART;TZID=Europe/Paris:20260106T100000\r\nEND:VEVENT\r\n\
         BEGIN:VEVENT\r\nUID:stays\r\nDTSTART:20260101T090000\r\nEND:VEVENT\r\n",
    );
    let mut into = calendar("BEGIN:VEVENT\r\nUID:o\r\nDTSTART;TZID=Asia/Tokyo:20260105T090000\r\nEND:VEVENT\r\n");
    let moved = take_with_uid(&mut from.events, 0);
    assert_eq!((moved.len(), from.events.len()), (2, 1));
    move_into(&mut into, moved, &from);
    assert_eq!(into.tzids, ["Asia/Tokyo", "Europe/Paris"]);
    assert_eq!(into.events[1].start.zone, Zone::Tzid(1));
    assert!(write(&into).contains("RECURRENCE-ID;TZID=Europe/Paris:20260106T090000\r\n"));
    // a replaced occurrence on its own
    let mut cal = weekly(";COUNT=2");
    let d = draft(at(1, 13, 9), at(1, 13, 10), "Moved", None);
    let i = apply(
        &mut cal.events,
        Some((0, secs(1, 12, 9))),
        Scope::One,
        &d,
        "unused",
        None,
        0,
    );
    make_standalone(&mut cal.events, i, "own");
    assert_eq!(cal.events[i].uid, "own");
    assert_eq!(
        seen(&cal),
        [
            (secs(1, 5, 9), "Sync".to_string()),
            (secs(1, 13, 9), "Moved".to_string())
        ]
    );
}
