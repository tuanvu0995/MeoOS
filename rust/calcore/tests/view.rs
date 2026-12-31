//! Tests of what the views need: the settings file, the words for dates and rules, typed dates and times, and
//! the placing of events.

use calcore::conf::{self, View};
use calcore::date::{Date, Weekday, DAY};
use calcore::event::{Freq, Rule};
use calcore::layout::{day_blocks, is_bar, week_bars};
use calcore::recur::Occurrence;
use calcore::text::*;

fn d(y: u16, m: u8, day: u8) -> Date {
    Date::new(y, m, day).unwrap()
}

#[test]
fn settings_file_round_trip_and_damage() {
    let c = conf::defaults();
    assert_eq!(
        c.calendars
            .iter()
            .map(|e| (e.file.as_str(), e.color))
            .collect::<Vec<_>>(),
        [
            ("personal.ics", 0),
            ("work.ics", 1),
            ("family.ics", 2),
            ("holidays.ics", 3)
        ]
    );
    assert_eq!(conf::parse(&conf::format(&c)), c);
    let mut changed = c.clone();
    changed.view = View::Week;
    changed.calendars[1].shown = false;
    changed.calendars[1].name = "Work, team".into();
    assert_eq!(conf::parse(&conf::format(&changed)), changed);
    changed.last = "work.ics".into();
    assert_eq!(conf::parse(&conf::format(&changed)), changed);
    assert_eq!(conf::parse("last = ../x.ics").last, "");
    // damage: no file, junk, paths that leave the folder, the same file twice, too many
    assert_eq!(conf::parse(""), c);
    assert_eq!(
        conf::parse("view = year\ncalendar = ../x.ics, red, shown, X\ncalendar = a.ics, plaid\nnonsense"),
        c
    );
    let many: String = (0..20)
        .map(|i| format!("calendar = c{i}.ics, plaid, shown, C{i}\ncalendar = c{i}.ics, red, shown, again\n"))
        .collect();
    let got = conf::parse(&many);
    assert_eq!(got.calendars.len(), 8);
    assert_eq!((got.calendars[0].color, got.calendars[0].name.as_str()), (0, "C0"));
    for bad in ["", ".ics", "A.ics", "a/b.ics", "a.txt", "a b.ics"] {
        assert!(!conf::valid_file(bad), "{bad}");
    }
    assert_eq!(conf::file_for("Work", &c.calendars), "work-2.ics");
    assert_eq!(conf::file_for("Lịch của tôi", &[]), "l-ch-c-a-t-i.ics");
    assert_eq!(conf::file_for("!!!", &[]), "calendar.ics");
}

#[test]
fn titles() {
    assert_eq!(month_title(d(2026, 12, 24)), "December 2026");
    assert_eq!(week_title(d(2026, 12, 21)), "21 - 27 December 2026");
    assert_eq!(week_title(d(2026, 12, 28)), "28 December - 3 January 2027");
    assert_eq!(day_title(d(2026, 12, 24)), "Thursday 24 December 2026");
    assert_eq!(date_field(d(2026, 1, 5)), "2026-01-05");
    assert_eq!(time_of(9 * 3600 + 30 * 60), "09:30");
}

#[test]
fn typed_dates_and_times() {
    assert_eq!(parse_date(" 2026-1-5 "), Some(d(2026, 1, 5)));
    for bad in [
        "",
        "2026-02-29",
        "26-01-05",
        "1969-12-31",
        "2100-01-01",
        "2026-01",
        "2026-01-05-1",
        "2026-+1-05",
    ] {
        assert_eq!(parse_date(bad), None, "{bad}");
    }
    for (text, secs) in [
        ("09:30", 34_200),
        ("9:30", 34_200),
        ("9.30", 34_200),
        ("930", 34_200),
        ("0930", 34_200),
        ("9", 32_400),
        ("23:59", 86_340),
        ("0", 0),
    ] {
        assert_eq!(parse_time(text), Some(secs), "{text}");
    }
    for bad in ["", "24:00", "9:60", "9:5", "12345", "ab", "-1", "9:30pm"] {
        assert_eq!(parse_time(bad), None, "{bad}");
    }
}

#[test]
fn rules_and_reminders_in_words() {
    let thu = d(2026, 12, 24);
    let mut r = Rule::every(Freq::Weekly);
    assert_eq!(repeat_line(&r, thu), "Every week");
    r.by_day = vec![(0, Weekday::Thu)];
    assert_eq!(repeat_line(&r, thu), "Every week");
    r.interval = 2;
    r.by_day = vec![(0, Weekday::Fri), (0, Weekday::Mon)];
    r.count = Some(8);
    assert_eq!(repeat_line(&r, thu), "Every 2 weeks on Mon, Fri, 8 times");
    let mut r = Rule::every(Freq::Monthly);
    r.by_day = vec![(-1, Weekday::Fri)];
    r.until = Some(calcore::event::Time::date(d(2027, 6, 30)));
    assert_eq!(repeat_line(&r, thu), "Every month until 30 Jun 2027 (custom)");
    assert_eq!(reminder_line(-600), "10 minutes before");
    assert_eq!(reminder_line(0), "At start");
    assert_eq!(reminder_line(-7200), "2 hours before");
    assert_eq!(reminder_line(32_400), "9 hours after");
}

fn occ(start: i64, end: i64, all_day: bool) -> Occurrence {
    Occurrence {
        event: 0,
        start,
        end,
        all_day,
        original: start,
    }
}

#[test]
fn bars_of_a_week() {
    let week = 100 * DAY;
    let h = 3600;
    let occs = [
        occ(week + 9 * h, week + 10 * h, false),                     // timed, Monday
        occ(week - DAY, week + 2 * DAY, true),                       // from last week to Tuesday
        occ(week + DAY, week + 2 * DAY, true),                       // Tuesday, one day
        occ(week + 2 * DAY + 22 * h, week + 3 * DAY + 2 * h, false), // over midnight: a bar
        occ(week + 6 * DAY, week + 9 * DAY, true),                   // Sunday into next week
        occ(week + 7 * DAY, week + 8 * DAY, true),                   // next week only
        occ(week + 4 * DAY + 23 * h, week + 5 * DAY, false),         // ends at midnight: not a bar
    ];
    assert!(is_bar(&occs[3]) && !is_bar(&occs[6]));
    let bars = week_bars(&occs, week);
    let get = |i: usize| {
        bars.iter()
            .find(|b| b.occ == i)
            .map(|b| (b.first, b.last, b.lane, b.from_before, b.to_after))
    };
    assert_eq!(get(1), Some((0, 1, 0, true, false)));
    assert_eq!(get(2), Some((1, 1, 1, false, false)));
    assert_eq!(get(3), Some((2, 3, 0, false, false)));
    assert_eq!(get(4), Some((6, 6, 0, false, true)));
    assert_eq!(get(5), None);
    assert_eq!(get(0), Some((0, 0, 1, false, false)));
    assert_eq!(get(6), Some((4, 4, 0, false, false)));
}

#[test]
fn blocks_of_a_day() {
    let h = 3600i64;
    let occs = [
        occ(9 * h, 11 * h, false),
        occ(10 * h, 12 * h, false),
        occ(11 * h, 12 * h, false),
        occ(14 * h, 14 * h, false), // no length
        occ(0, DAY, true),          // whole day: not a block
        occ(DAY - 600, DAY, false), // shorter than the minimum at the end of the day
    ];
    let blocks = day_blocks(&occs, 0, 1800);
    let get = |i: usize| {
        blocks
            .iter()
            .find(|b| b.occ == i)
            .map(|b| (b.top / 60, b.bottom / 60, b.column, b.columns))
    };
    assert_eq!(get(0), Some((540, 660, 0, 2)));
    assert_eq!(get(1), Some((600, 720, 1, 2)));
    assert_eq!(get(2), Some((660, 720, 0, 2)));
    assert_eq!(get(3), Some((840, 870, 0, 1)));
    assert_eq!(get(4), None);
    assert_eq!(get(5), Some((1410, 1440, 0, 1)));
    assert!(day_blocks(&occs, 5 * DAY, 1800).is_empty());
}
