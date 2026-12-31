use calcore::date::{Date, DateTime};
use calcore::event::{Calendar, Time, Zone};
use calcore::ical::parse;
use calcore::ical_write::write;
use calcore::import::{cancel, home, is_cancel, merge, seed, split_up, Merged};

fn calendar(body: &str) -> Calendar {
    parse(format!("BEGIN:VCALENDAR\r\n{body}END:VCALENDAR\r\n").as_bytes()).unwrap()
}

/// An event of 2026-01-05 09:00 with the lines of `extra`.
fn event(uid: &str, extra: &str) -> String {
    format!("BEGIN:VEVENT\r\nUID:{uid}\r\nDTSTART:20260105T090000\r\n{extra}END:VEVENT\r\n")
}

fn version(sequence: u32, stamp: u32, title: &str) -> Calendar {
    calendar(&event(
        "a",
        &format!("SEQUENCE:{sequence}\r\nDTSTAMP:202601{stamp:02}T000000Z\r\nSUMMARY:{title}\r\n"),
    ))
}

fn counts(added: usize, updated: usize, older: usize) -> Merged {
    Merged { added, updated, older }
}

#[test]
fn merge_adds_updates_and_keeps_components_once() {
    let file = "BEGIN:VTIMEZONE\r\nTZID:Europe/Paris\r\nEND:VTIMEZONE\r\n\
                BEGIN:VEVENT\r\nUID:a\r\nDTSTART;TZID=Europe/Paris:20260101T090000\r\nSUMMARY:one\r\nEND:VEVENT\r\n\
                BEGIN:VEVENT\r\nUID:b\r\nDTSTART:20260102T090000\r\nEND:VEVENT\r\n";
    let mut into = Calendar::default();
    assert_eq!(merge(&mut into, calendar(file)), counts(2, 0, 0));
    assert_eq!(merge(&mut into, calendar(file)), counts(0, 0, 0));
    let changed = file.replace("SUMMARY:one", "SUMMARY:two");
    assert_eq!(merge(&mut into, calendar(&changed)), counts(0, 1, 0));
    assert_eq!(into.events.len(), 2);
    assert_eq!(into.events[0].summary, "two");
    assert_eq!(into.other, ["BEGIN:VTIMEZONE", "TZID:Europe/Paris", "END:VTIMEZONE"]);
    assert_eq!(into.tzids, ["Europe/Paris"]);
}

#[test]
fn an_older_version_never_overwrites() {
    let mut into = Calendar::default();
    merge(&mut into, version(2, 10, "current"));
    assert_eq!(merge(&mut into, version(1, 20, "lower sequence")), counts(0, 0, 1));
    assert_eq!(merge(&mut into, version(2, 9, "older stamp")), counts(0, 0, 1));
    assert_eq!(into.events[0].summary, "current");
    assert_eq!(merge(&mut into, version(2, 10, "same stamp")), counts(0, 1, 0));
    assert_eq!(merge(&mut into, version(2, 11, "newer stamp")), counts(0, 1, 0));
    assert_eq!(merge(&mut into, version(3, 1, "higher sequence")), counts(0, 1, 0));
    assert_eq!(into.events[0].summary, "higher sequence");
}

#[test]
fn people_and_unknown_lines_are_kept_and_an_answer_is_taken() {
    let lines = |answer: &str| {
        format!(
            "DTSTAMP:20260101T000000Z\r\nORGANIZER;CN=Boss:mailto:boss@example.org\r\n\
             ATTENDEE;PARTSTAT={answer};CN=Me:mailto:me@example.org\r\nX-THING;A=1:kept\r\n"
        )
    };
    let mut into = calendar(&event("a", &lines("NEEDS-ACTION")));
    assert_eq!(
        merge(&mut into, calendar(&event("a", &lines("ACCEPTED")))),
        counts(0, 1, 0)
    );
    let text = write(&into);
    assert!(text.contains("ATTENDEE;PARTSTAT=ACCEPTED;CN=Me:mailto:me@example.org\r\n"));
    assert!(text.contains("ORGANIZER;CN=Boss:mailto:boss@example.org\r\n"));
    assert!(text.contains("X-THING;A=1:kept\r\n"));
}

#[test]
fn an_update_keeps_the_reminder_the_user_set() {
    let alarm = "BEGIN:VALARM\r\nACTION:DISPLAY\r\nTRIGGER:-PT5M\r\nEND:VALARM\r\n";
    let mut into = calendar(&event("a", alarm));
    merge(&mut into, calendar(&event("a", "SEQUENCE:1\r\n")));
    assert_eq!(into.events[0].more().alarms.len(), 1);
    assert_eq!(into.events[0].sequence(), 1);
}

#[test]
fn an_event_without_uid_is_not_added_twice() {
    let file = calendar("BEGIN:VEVENT\r\nDTSTART:20260105T090000\r\nSUMMARY:x\r\nEND:VEVENT\r\n");
    let mut into = Calendar::default();
    merge(&mut into, file.clone());
    assert_eq!(merge(&mut into, file), counts(0, 0, 0));
    assert_eq!(into.events.len(), 1);
}

#[test]
fn a_file_is_divided_by_where_its_events_are() {
    let work = calendar(&event("w", ""));
    let home_cal = calendar(&event("h", ""));
    let all = [&work, &home_cal];
    assert_eq!(home(&all, "h"), Some(1));
    assert_eq!(home(&all, "x"), None);
    assert_eq!(home(&all, ""), None);
    let file = calendar(&[event("h", ""), event("x", ""), event("w", "")].concat());
    let parts = split_up(&all, file);
    assert_eq!(parts.new.events.len(), 1);
    assert_eq!(parts.new.events[0].uid, "x");
    let known: Vec<(usize, &str)> = parts
        .known
        .iter()
        .map(|(i, c)| (*i, c.events[0].uid.as_str()))
        .collect();
    assert_eq!(known, [(1, "h"), (0, "w")]);
}

/// A weekly series on Mondays with its second occurrence replaced.
fn series() -> Calendar {
    calendar(&format!(
        "{}BEGIN:VEVENT\r\nUID:s\r\nRECURRENCE-ID:20260112T090000\r\nDTSTART:20260112T110000\r\nEND:VEVENT\r\n",
        event("s", "SEQUENCE:1\r\nRRULE:FREQ=WEEKLY\r\n")
    ))
}

fn cancellation(body: &str) -> Calendar {
    calendar(&format!("METHOD:CANCEL\r\n{body}"))
}

#[test]
fn a_cancellation_is_told_by_its_method() {
    assert!(is_cancel(&cancellation("")));
    assert!(!is_cancel(&calendar("METHOD:REQUEST\r\n")));
}

#[test]
fn cancelling_takes_the_series_or_one_occurrence() {
    let mut into = series();
    let older = cancellation(&event("s", "SEQUENCE:0\r\n"));
    assert_eq!(cancel(&mut into, &older, 0), 0);

    // the third occurrence: a removed date
    let third = cancellation(&event("s", "SEQUENCE:1\r\nRECURRENCE-ID:20260119T090000\r\n"));
    assert_eq!(cancel(&mut into, &third, 0), 1);
    assert_eq!(cancel(&mut into, &third, 0), 0);
    let day = |d| Time {
        at: DateTime::new(Date::new(2026, 1, d).unwrap(), 9, 0, 0).unwrap(),
        zone: Zone::Floating,
    };
    assert_eq!(into.events[0].more().exdates, [day(19)]);

    // the replaced one: it goes, and its date with it
    let second = cancellation(&event("s", "SEQUENCE:2\r\nRECURRENCE-ID:20260112T090000\r\n"));
    assert_eq!(cancel(&mut into, &second, 0), 1);
    assert_eq!(into.events.len(), 1);
    assert_eq!(into.events[0].more().exdates, [day(19), day(12)]);

    assert_eq!(cancel(&mut into, &cancellation(&event("s", "SEQUENCE:2\r\n")), 0), 1);
    assert!(into.events.is_empty());
    assert_eq!(cancel(&mut into, &cancellation(&event("s", "")), 0), 0);
}

#[test]
fn a_new_event_is_filled_from_a_file_without_a_start() {
    let data = b"BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nSUMMARY:Call Ann\\, soon\r\nDESCRIPTION:a\\nb\r\n\
                 BEGIN:VALARM\r\nDESCRIPTION:no\r\nEND:VALARM\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";
    let s = seed(data).unwrap();
    assert_eq!(s.summary, "Call Ann, soon");
    assert_eq!(s.description, "a\nb");
    assert_eq!(s.start, None);
}

#[test]
fn a_new_event_takes_the_times_of_a_file() {
    let data = format!(
        "BEGIN:VCALENDAR\r\n{}END:VCALENDAR\r\n",
        event("a", "DURATION:PT1H30M\r\n")
    );
    let s = seed(data.as_bytes()).unwrap();
    assert_eq!(s.start.unwrap().at.hour, 9);
    assert_eq!((s.end.unwrap().at.hour, s.end.unwrap().at.minute), (10, 30));
}
