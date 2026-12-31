//! Tests of the expansion of repeating events. The first part runs the examples of RFC 5545 section 3.8.5.3
//! that fall inside the supported subset; each lists the dates the RFC gives.

use calcore::date::{Date, DateTime, DAY};
use calcore::event::Calendar;
use calcore::ical::parse;
use calcore::recur::{instances, Occurrence, Series, HORIZON, MAX_STEPS};

/// New York in winter, the zone of the RFC's examples: UNTIL values there are given in UTC.
const EST: i32 = -5 * 3600;

fn secs(y: u16, m: u8, d: u8, h: u8, mi: u8) -> i64 {
    DateTime::new(Date::new(y, m, d).unwrap(), h, mi, 0).unwrap().to_secs()
}

fn calendar(events: &str) -> Calendar {
    parse(format!("BEGIN:VCALENDAR\r\n{events}END:VCALENDAR\r\n").as_bytes()).unwrap()
}

fn event(lines: &str) -> String {
    format!("BEGIN:VEVENT\r\nUID:{}\r\n{lines}\r\nEND:VEVENT\r\n", lines.len())
}

/// Every occurrence from 1990 to the horizon.
fn all(cal: &Calendar, offset: i32) -> Vec<Occurrence> {
    let mut out = Vec::new();
    assert!(Series::new(&cal.events, offset).occurrences(secs(1990, 1, 1, 0, 0), HORIZON, 100_000, &mut out));
    out
}

/// Expands one event the way the RFC writes its examples and compares the first dates (all of them when
/// `whole` is set) with `(year, month, day)` triples; every occurrence must be at 09:00.
fn rfc(start: &str, rule: &str, whole: bool, expected: &[(u16, u8, u8)]) {
    let cal = calendar(&event(&format!(
        "DTSTART;TZID=America/New_York:{start}\r\nRRULE:{rule}"
    )));
    assert!(cal.events[0].rule.is_some(), "{rule} was not read");
    let got = all(&cal, EST);
    assert!(got
        .iter()
        .all(|o| o.start % DAY == 9 * 3600 && o.end == o.start && o.original == o.start));
    let dates: Vec<(u16, u8, u8)> = got
        .iter()
        .map(|o| DateTime::from_secs(o.start).date)
        .map(|d| (d.year, d.month, d.day))
        .collect();
    if whole {
        assert_eq!(dates, expected, "{rule}");
    } else {
        assert!(dates.len() > expected.len(), "{rule}");
        assert_eq!(&dates[..expected.len()], expected, "{rule}");
    }
    // any window gives the same occurrences as cutting the whole list: the shortcut to the window is exact
    let series = Series::new(&cal.events, EST);
    let first = got[0].start;
    for (from, len) in [(0, 40), (35, 1), (100, 31), (399, 7), (1000, 366), (2500, 3)] {
        let (a, b) = (first + from * DAY - 3600, first + (from + len) * DAY);
        let mut window = Vec::new();
        series.occurrences(a, b, 100_000, &mut window);
        let cut: Vec<Occurrence> = got.iter().filter(|o| o.start >= a && o.start < b).copied().collect();
        assert_eq!(window, cut, "{rule} window {from}+{len}");
    }
}

/// `(1997, month, day)` for each day.
fn in_1997(month: u8, days: &[u8]) -> Vec<(u16, u8, u8)> {
    days.iter().map(|&d| (1997, month, d)).collect()
}

const SEP2: &str = "19970902T090000";

#[test]
fn rfc_daily() {
    rfc(
        SEP2,
        "FREQ=DAILY;COUNT=10",
        true,
        &in_1997(9, &[2, 3, 4, 5, 6, 7, 8, 9, 10, 11]),
    );

    // daily until December 24, 1997: September 2 to December 23
    let cal = calendar(&event(
        "DTSTART;TZID=America/New_York:19970902T090000\r\nRRULE:FREQ=DAILY;UNTIL=19971224T000000Z",
    ));
    let got = all(&cal, EST);
    assert_eq!(got.len(), 29 + 31 + 30 + 23);
    assert_eq!(got.last().unwrap().start, secs(1997, 12, 23, 9, 0));

    rfc(
        SEP2,
        "FREQ=DAILY;INTERVAL=2",
        false,
        &[
            in_1997(9, &[2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30]),
            in_1997(10, &[2, 4, 6]),
        ]
        .concat(),
    );
    rfc(
        SEP2,
        "FREQ=DAILY;INTERVAL=10;COUNT=5",
        true,
        &[in_1997(9, &[2, 12, 22]), in_1997(10, &[2, 12])].concat(),
    );
}

#[test]
fn rfc_every_day_in_january_for_three_years() {
    let january: Vec<(u16, u8, u8)> = (1998..=2000).flat_map(|y| (1..=31).map(move |d| (y, 1, d))).collect();
    rfc(
        "19980101T090000",
        "FREQ=YEARLY;UNTIL=20000131T140000Z;BYMONTH=1;BYDAY=SU,MO,TU,WE,TH,FR,SA",
        true,
        &january,
    );
    rfc(
        "19980101T090000",
        "FREQ=DAILY;UNTIL=20000131T140000Z;BYMONTH=1",
        true,
        &january,
    );
}

#[test]
fn rfc_weekly() {
    rfc(
        SEP2,
        "FREQ=WEEKLY;COUNT=10",
        true,
        &[
            in_1997(9, &[2, 9, 16, 23, 30]),
            in_1997(10, &[7, 14, 21, 28]),
            in_1997(11, &[4]),
        ]
        .concat(),
    );
    rfc(
        SEP2,
        "FREQ=WEEKLY;UNTIL=19971224T000000Z",
        true,
        &[
            in_1997(9, &[2, 9, 16, 23, 30]),
            in_1997(10, &[7, 14, 21, 28]),
            in_1997(11, &[4, 11, 18, 25]),
            in_1997(12, &[2, 9, 16, 23]),
        ]
        .concat(),
    );
    rfc(
        SEP2,
        "FREQ=WEEKLY;INTERVAL=2;WKST=SU",
        false,
        &[
            in_1997(9, &[2, 16, 30]),
            in_1997(10, &[14, 28]),
            in_1997(11, &[11, 25]),
            in_1997(12, &[9, 23]),
            vec![(1998, 1, 6), (1998, 1, 20), (1998, 2, 3), (1998, 2, 17)],
        ]
        .concat(),
    );
    let tue_thu = [in_1997(9, &[2, 4, 9, 11, 16, 18, 23, 25, 30]), in_1997(10, &[2])].concat();
    rfc(
        SEP2,
        "FREQ=WEEKLY;UNTIL=19971007T000000Z;WKST=SU;BYDAY=TU,TH",
        true,
        &tue_thu,
    );
    rfc(SEP2, "FREQ=WEEKLY;COUNT=10;WKST=SU;BYDAY=TU,TH", true, &tue_thu);
    rfc(
        "19970901T090000",
        "FREQ=WEEKLY;INTERVAL=2;UNTIL=19971224T000000Z;WKST=SU;BYDAY=MO,WE,FR",
        true,
        &[
            in_1997(9, &[1, 3, 5, 15, 17, 19, 29]),
            in_1997(10, &[1, 3, 13, 15, 17, 27, 29, 31]),
            in_1997(11, &[10, 12, 14, 24, 26, 28]),
            in_1997(12, &[8, 10, 12, 22]),
        ]
        .concat(),
    );
    rfc(
        SEP2,
        "FREQ=WEEKLY;INTERVAL=2;COUNT=8;WKST=SU;BYDAY=TU,TH",
        true,
        &[in_1997(9, &[2, 4, 16, 18, 30]), in_1997(10, &[2, 14, 16])].concat(),
    );
}

#[test]
fn rfc_week_start_changes_the_result() {
    rfc(
        "19970805T090000",
        "FREQ=WEEKLY;INTERVAL=2;COUNT=4;BYDAY=TU,SU;WKST=MO",
        true,
        &in_1997(8, &[5, 10, 19, 24]),
    );
    rfc(
        "19970805T090000",
        "FREQ=WEEKLY;INTERVAL=2;COUNT=4;BYDAY=TU,SU;WKST=SU",
        true,
        &in_1997(8, &[5, 17, 19, 31]),
    );
}

#[test]
fn rfc_monthly_by_weekday() {
    rfc(
        "19970905T090000",
        "FREQ=MONTHLY;COUNT=10;BYDAY=1FR",
        true,
        &[
            (1997, 9, 5),
            (1997, 10, 3),
            (1997, 11, 7),
            (1997, 12, 5),
            (1998, 1, 2),
            (1998, 2, 6),
            (1998, 3, 6),
            (1998, 4, 3),
            (1998, 5, 1),
            (1998, 6, 5),
        ],
    );
    rfc(
        "19970905T090000",
        "FREQ=MONTHLY;UNTIL=19971224T000000Z;BYDAY=1FR",
        true,
        &[(1997, 9, 5), (1997, 10, 3), (1997, 11, 7), (1997, 12, 5)],
    );
    rfc(
        "19970907T090000",
        "FREQ=MONTHLY;INTERVAL=2;COUNT=10;BYDAY=1SU,-1SU",
        true,
        &[
            (1997, 9, 7),
            (1997, 9, 28),
            (1997, 11, 2),
            (1997, 11, 30),
            (1998, 1, 4),
            (1998, 1, 25),
            (1998, 3, 1),
            (1998, 3, 29),
            (1998, 5, 3),
            (1998, 5, 31),
        ],
    );
    rfc(
        "19970922T090000",
        "FREQ=MONTHLY;COUNT=6;BYDAY=-2MO",
        true,
        &[
            (1997, 9, 22),
            (1997, 10, 20),
            (1997, 11, 17),
            (1997, 12, 22),
            (1998, 1, 19),
            (1998, 2, 16),
        ],
    );
    rfc(
        SEP2,
        "FREQ=MONTHLY;INTERVAL=2;BYDAY=TU",
        false,
        &[
            in_1997(9, &[2, 9, 16, 23, 30]),
            in_1997(11, &[4, 11, 18, 25]),
            vec![
                (1998, 1, 6),
                (1998, 1, 13),
                (1998, 1, 20),
                (1998, 1, 27),
                (1998, 3, 3),
                (1998, 3, 10),
                (1998, 3, 17),
                (1998, 3, 24),
                (1998, 3, 31),
            ],
        ]
        .concat(),
    );
}

#[test]
fn rfc_monthly_by_day_of_month() {
    rfc(
        "19970928T090000",
        "FREQ=MONTHLY;BYMONTHDAY=-3",
        false,
        &[
            (1997, 9, 28),
            (1997, 10, 29),
            (1997, 11, 28),
            (1997, 12, 29),
            (1998, 1, 29),
            (1998, 2, 26),
        ],
    );
    rfc(
        SEP2,
        "FREQ=MONTHLY;COUNT=10;BYMONTHDAY=2,15",
        true,
        &[
            (1997, 9, 2),
            (1997, 9, 15),
            (1997, 10, 2),
            (1997, 10, 15),
            (1997, 11, 2),
            (1997, 11, 15),
            (1997, 12, 2),
            (1997, 12, 15),
            (1998, 1, 2),
            (1998, 1, 15),
        ],
    );
    rfc(
        "19970930T090000",
        "FREQ=MONTHLY;COUNT=10;BYMONTHDAY=1,-1",
        true,
        &[
            (1997, 9, 30),
            (1997, 10, 1),
            (1997, 10, 31),
            (1997, 11, 1),
            (1997, 11, 30),
            (1997, 12, 1),
            (1997, 12, 31),
            (1998, 1, 1),
            (1998, 1, 31),
            (1998, 2, 1),
        ],
    );
    rfc(
        "19970910T090000",
        "FREQ=MONTHLY;INTERVAL=18;COUNT=10;BYMONTHDAY=10,11,12,13,14,15",
        true,
        &[
            in_1997(9, &[10, 11, 12, 13, 14, 15]),
            vec![(1999, 3, 10), (1999, 3, 11), (1999, 3, 12), (1999, 3, 13)],
        ]
        .concat(),
    );
    // "an example where an invalid date (i.e., February 30) is ignored"
    rfc(
        "20070115T090000",
        "FREQ=MONTHLY;BYMONTHDAY=15,30;COUNT=5",
        true,
        &[
            (2007, 1, 15),
            (2007, 1, 30),
            (2007, 2, 15),
            (2007, 3, 15),
            (2007, 3, 30),
        ],
    );
}

#[test]
fn rfc_monthly_by_weekday_and_day_of_month() {
    // every Friday the 13th; the RFC removes the start itself with an EXDATE
    let cal = calendar(&event(
        "DTSTART;TZID=America/New_York:19970902T090000\r\nEXDATE;TZID=America/New_York:19970902T090000\r\nRRULE:FREQ=MONTHLY;BYDAY=FR;BYMONTHDAY=13",
    ));
    let got: Vec<i64> = all(&cal, EST).iter().take(5).map(|o| o.start).collect();
    assert_eq!(
        got,
        [
            secs(1998, 2, 13, 9, 0),
            secs(1998, 3, 13, 9, 0),
            secs(1998, 11, 13, 9, 0),
            secs(1999, 8, 13, 9, 0),
            secs(2000, 10, 13, 9, 0)
        ]
    );
    // the first Saturday that follows the first Sunday of the month
    rfc(
        "19970913T090000",
        "FREQ=MONTHLY;BYDAY=SA;BYMONTHDAY=7,8,9,10,11,12,13",
        false,
        &[
            (1997, 9, 13),
            (1997, 10, 11),
            (1997, 11, 8),
            (1997, 12, 13),
            (1998, 1, 10),
            (1998, 2, 7),
            (1998, 3, 7),
            (1998, 4, 11),
            (1998, 5, 9),
            (1998, 6, 13),
        ],
    );
}

#[test]
fn rfc_yearly() {
    let june_july: Vec<(u16, u8, u8)> = (1997..=2001).flat_map(|y| [(y, 6, 10), (y, 7, 10)]).collect();
    rfc("19970610T090000", "FREQ=YEARLY;COUNT=10;BYMONTH=6,7", true, &june_july);
    rfc(
        "19970310T090000",
        "FREQ=YEARLY;INTERVAL=2;COUNT=10;BYMONTH=1,2,3",
        true,
        &[
            (1997, 3, 10),
            (1999, 1, 10),
            (1999, 2, 10),
            (1999, 3, 10),
            (2001, 1, 10),
            (2001, 2, 10),
            (2001, 3, 10),
            (2003, 1, 10),
            (2003, 2, 10),
            (2003, 3, 10),
        ],
    );
    // every 20th Monday of the year
    rfc(
        "19970519T090000",
        "FREQ=YEARLY;BYDAY=20MO",
        false,
        &[(1997, 5, 19), (1998, 5, 18), (1999, 5, 17)],
    );
    // every Thursday in March
    rfc(
        "19970313T090000",
        "FREQ=YEARLY;BYMONTH=3;BYDAY=TH",
        false,
        &[
            (1997, 3, 13),
            (1997, 3, 20),
            (1997, 3, 27),
            (1998, 3, 5),
            (1998, 3, 12),
            (1998, 3, 19),
            (1998, 3, 26),
            (1999, 3, 4),
            (1999, 3, 11),
            (1999, 3, 18),
            (1999, 3, 25),
        ],
    );
    // every Thursday, but only during June, July and August
    rfc(
        "19970605T090000",
        "FREQ=YEARLY;BYDAY=TH;BYMONTH=6,7,8",
        false,
        &[
            in_1997(6, &[5, 12, 19, 26]),
            in_1997(7, &[3, 10, 17, 24, 31]),
            in_1997(8, &[7, 14, 21, 28]),
            vec![(1998, 6, 4), (1998, 6, 11)],
        ]
        .concat(),
    );
    // every four years, the first Tuesday after a Monday in November (U.S. presidential election day)
    rfc(
        "19961105T090000",
        "FREQ=YEARLY;INTERVAL=4;BYMONTH=11;BYDAY=TU;BYMONTHDAY=2,3,4,5,6,7,8",
        false,
        &[(1996, 11, 5), (2000, 11, 7), (2004, 11, 2)],
    );
}

#[test]
fn rfc_examples_outside_the_subset_show_the_start_only() {
    for rule in [
        "FREQ=YEARLY;INTERVAL=3;COUNT=10;BYYEARDAY=1,100,200",
        "FREQ=YEARLY;BYWEEKNO=20;BYDAY=MO",
        "FREQ=MONTHLY;COUNT=3;BYDAY=TU,WE,TH;BYSETPOS=3",
        "FREQ=MONTHLY;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-2",
        "FREQ=HOURLY;INTERVAL=3;UNTIL=19970902T170000Z",
        "FREQ=MINUTELY;INTERVAL=15;COUNT=6",
        "FREQ=DAILY;BYHOUR=9,10,11,12,13,14,15,16;BYMINUTE=0,20,40",
    ] {
        let cal = calendar(&event(&format!(
            "DTSTART;TZID=America/New_York:19970902T090000\r\nRRULE:{rule}"
        )));
        assert!(cal.events[0].has_foreign_rule(), "{rule}");
        let got = all(&cal, EST);
        assert_eq!(got.len(), 1, "{rule}");
        assert_eq!(got[0].start, secs(1997, 9, 2, 9, 0));
    }
}

#[test]
fn yearly_rules_beyond_the_rfc_examples() {
    // February 29 exists in leap years only
    rfc(
        "20240229T090000",
        "FREQ=YEARLY",
        false,
        &[(2024, 2, 29), (2028, 2, 29), (2032, 2, 29)],
    );
    // the 31st: months without one are skipped
    rfc(
        "20260131T090000",
        "FREQ=MONTHLY",
        false,
        &[(2026, 1, 31), (2026, 3, 31), (2026, 5, 31), (2026, 7, 31)],
    );
    // the last Sunday of the year, and every Monday of the year
    rfc(
        "20261227T090000",
        "FREQ=YEARLY;BYDAY=-1SU",
        false,
        &[(2026, 12, 27), (2027, 12, 26), (2028, 12, 31)],
    );
    rfc(
        "20260105T090000",
        "FREQ=YEARLY;BYDAY=MO;COUNT=4",
        true,
        &[(2026, 1, 5), (2026, 1, 12), (2026, 1, 19), (2026, 1, 26)],
    );
    // a day of the month without BYMONTH: that day in every month
    rfc(
        "20260115T090000",
        "FREQ=YEARLY;BYMONTHDAY=15;COUNT=3",
        true,
        &[(2026, 1, 15), (2026, 2, 15), (2026, 3, 15)],
    );
    // the fourth Thursday of November
    rfc(
        "20261126T090000",
        "FREQ=YEARLY;BYMONTH=11;BYDAY=4TH",
        false,
        &[(2026, 11, 26), (2027, 11, 25), (2028, 11, 23)],
    );
    // a start that the rule itself does not select is still the first occurrence, and counted
    rfc(
        "20260101T090000",
        "FREQ=WEEKLY;BYDAY=MO;COUNT=3",
        true,
        &[(2026, 1, 1), (2026, 1, 5), (2026, 1, 12)],
    );
    // daily on working days
    rfc(
        "20260102T090000",
        "FREQ=DAILY;BYDAY=MO,TU,WE,TH,FR;COUNT=4",
        true,
        &[(2026, 1, 2), (2026, 1, 5), (2026, 1, 6), (2026, 1, 7)],
    );
}

#[test]
fn whole_day_events() {
    // a three-day event every year, with a date-only UNTIL that includes its day
    let cal = calendar(&event(
        "DTSTART;VALUE=DATE:20260430\r\nDTEND;VALUE=DATE:20260503\r\nRRULE:FREQ=YEARLY;UNTIL=20280430",
    ));
    let got = all(&cal, 7 * 3600);
    assert_eq!(got.len(), 3);
    assert!(got
        .iter()
        .all(|o| o.all_day && o.end - o.start == 3 * DAY && o.start % DAY == 0));
    assert_eq!(got[2].start, secs(2028, 4, 30, 0, 0));
    // it is found by a range that touches only its last day, and not by the day after
    let series = Series::new(&cal.events, 7 * 3600);
    let mut out = Vec::new();
    series.occurrences(secs(2027, 5, 2, 0, 0), secs(2027, 5, 3, 0, 0), 10, &mut out);
    assert_eq!(out.len(), 1);
    assert_eq!(out[0].start, secs(2027, 4, 30, 0, 0));
    out.clear();
    series.occurrences(secs(2027, 5, 3, 0, 0), secs(2027, 5, 4, 0, 0), 10, &mut out);
    assert!(out.is_empty());
    // a date-only EXDATE removes the occurrence of that day
    let cal = calendar(&event(
        "DTSTART;VALUE=DATE:20260105\r\nRRULE:FREQ=DAILY;COUNT=4\r\nEXDATE;VALUE=DATE:20260106",
    ));
    let days: Vec<i64> = all(&cal, 0)
        .iter()
        .map(|o| o.start / DAY - secs(2026, 1, 1, 0, 0) / DAY + 1)
        .collect();
    assert_eq!(days, [5, 7, 8]);
}

#[test]
fn utc_events_move_with_the_offset_and_written_times_do_not() {
    let cal = calendar(
        &[
            event("DTSTART:20260105T200000Z\r\nDTEND:20260105T210000Z\r\nRRULE:FREQ=DAILY;COUNT=2"),
            event("DTSTART:20260105T200000"),
        ]
        .concat(),
    );
    let got = all(&cal, 7 * 3600);
    assert_eq!(
        got.iter().map(|o| (o.event, o.start)).collect::<Vec<_>>(),
        [
            (1, secs(2026, 1, 5, 20, 0)),
            (0, secs(2026, 1, 6, 3, 0)),
            (0, secs(2026, 1, 7, 3, 0))
        ]
    );
    assert_eq!(got[1].end, secs(2026, 1, 6, 4, 0));
    // the original start stays on the event's own clock, ready for an EXDATE
    assert_eq!(got[1].original, secs(2026, 1, 5, 20, 0));
    // the local day of a UTC event depends on the offset
    let series = Series::new(&cal.events, -8 * 3600);
    let mut out = Vec::new();
    series.occurrences(secs(2026, 1, 5, 0, 0), secs(2026, 1, 6, 0, 0), 10, &mut out);
    assert_eq!(
        out.iter().map(|o| (o.event, o.start)).collect::<Vec<_>>(),
        [(0, secs(2026, 1, 5, 12, 0)), (1, secs(2026, 1, 5, 20, 0))]
    );
}

#[test]
fn removed_and_replaced_occurrences() {
    let cal = calendar(
        &[
            "BEGIN:VEVENT\r\nUID:series\r\nDTSTART:20260105T090000Z\r\nDTEND:20260105T100000Z\r\nRRULE:FREQ=WEEKLY;COUNT=5\r\n\
             EXDATE:20260112T090000Z\r\nEND:VEVENT\r\n",
            // the third meeting is moved a day later and made longer
            "BEGIN:VEVENT\r\nUID:series\r\nRECURRENCE-ID:20260119T090000Z\r\nDTSTART:20260120T140000Z\r\nDTEND:20260120T160000Z\r\nEND:VEVENT\r\n",
            // a replacement of another series changes nothing here
            "BEGIN:VEVENT\r\nUID:other\r\nRECURRENCE-ID:20260126T090000Z\r\nDTSTART:20260301T090000Z\r\nEND:VEVENT\r\n",
        ]
        .concat(),
    );
    let got = all(&cal, 0);
    let seen: Vec<(usize, i64, i64)> = got.iter().map(|o| (o.event, o.start, o.end - o.start)).collect();
    assert_eq!(
        seen,
        [
            (0, secs(2026, 1, 5, 9, 0), 3600),
            (1, secs(2026, 1, 20, 14, 0), 7200),
            (0, secs(2026, 1, 26, 9, 0), 3600),
            (0, secs(2026, 2, 2, 9, 0), 3600),
            (2, secs(2026, 3, 1, 9, 0), 0),
        ]
    );
    // the replacement remembers which occurrence it stands for
    assert_eq!(got[1].original, secs(2026, 1, 19, 9, 0));
    // the removed and the replaced occurrence still count towards COUNT=5: the series ends on February 2
    let series = Series::new(&cal.events, 0);
    assert_eq!(series.next(0, secs(2026, 2, 2, 9, 0)), None);
    // next() skips what was removed or replaced
    assert_eq!(
        series.next(0, secs(2026, 1, 5, 9, 0)).unwrap().start,
        secs(2026, 1, 26, 9, 0)
    );
    assert_eq!(series.next(0, 0).unwrap().start, secs(2026, 1, 5, 9, 0));
    assert_eq!(series.next(1, 0).unwrap().start, secs(2026, 1, 20, 14, 0));
    assert_eq!(series.next(1, secs(2026, 1, 20, 14, 0)), None);
    assert_eq!(series.next(99, 0), None);
}

#[test]
fn ranges_and_limits() {
    let cal = calendar(
        &[
            event("DTSTART:20260105T230000\r\nDTEND:20260106T010000"),
            event("DTSTART:20260106T000000"),
            event("DTSTART:20260101T080000\r\nRRULE:FREQ=DAILY"),
        ]
        .concat(),
    );
    let series = Series::new(&cal.events, 0);
    let day = |d: u8| (secs(2026, 1, d, 0, 0), secs(2026, 1, d + 1, 0, 0));
    let find = |from: i64, to: i64| {
        let mut out = Vec::new();
        assert!(series.occurrences(from, to, 1000, &mut out));
        out.iter().map(|o| o.event).collect::<Vec<_>>()
    };
    // an event over midnight is in both days; one without a length is in the day it starts
    assert_eq!(find(day(5).0, day(5).1), [2, 0]);
    assert_eq!(find(day(6).0, day(6).1), [0, 1, 2]);
    assert_eq!(find(day(7).0, day(7).1), [2]);
    // an event that ends exactly where the range starts is not in it
    assert_eq!(
        find(secs(2026, 1, 6, 1, 0), secs(2026, 1, 6, 2, 0)),
        Vec::<usize>::new()
    );
    assert_eq!(find(day(5).0, day(5).0), Vec::<usize>::new());
    // the limit stops the work and says so; what was found is kept, earlier results are left alone
    let mut out = vec![Occurrence {
        event: 7,
        start: 0,
        end: 0,
        all_day: false,
        original: 0,
    }];
    assert!(!series.occurrences(0, HORIZON, 50, &mut out));
    assert_eq!((out.len(), out[0].event), (51, 7));
    // nothing repeats past the horizon
    let mut out = Vec::new();
    series.occurrences(HORIZON - DAY, i64::MAX, 1000, &mut out);
    assert_eq!(out.len(), 1);
    assert_eq!(series.next(2, HORIZON), None);
    // an empty list and extreme ranges are fine
    assert!(Series::new(&[], 0).occurrences(i64::MIN, i64::MAX, 10, &mut out));
    assert!(series.occurrences(i64::MIN, i64::MIN + 5, 10, &mut out));
    assert!(series.occurrences(i64::MAX - 5, i64::MAX, 10, &mut out));
}

#[test]
fn work_is_bounded() {
    // rules that never or almost never match, a huge interval, a count that is never reached, a start in year 1
    for (start, rule) in [
        ("20260101T090000", "FREQ=DAILY;BYMONTH=2;BYMONTHDAY=30"),
        ("20260101T090000", "FREQ=YEARLY;BYMONTH=2;BYMONTHDAY=31"),
        ("20260101T090000", "FREQ=DAILY;INTERVAL=65535"),
        ("20260101T090000", "FREQ=YEARLY;INTERVAL=65535"),
        ("20260101T090000", "FREQ=MONTHLY;INTERVAL=65535;BYDAY=MO"),
        ("20260101T090000", "FREQ=WEEKLY;COUNT=4294967295"),
        ("00010101T090000", "FREQ=DAILY;COUNT=4000000000"),
        ("99991231T090000", "FREQ=DAILY"),
        ("99990101T090000", "FREQ=WEEKLY;INTERVAL=65535;BYDAY=MO,SU"),
    ] {
        let cal = calendar(&event(&format!("DTSTART:{start}\r\nRRULE:{rule}")));
        let rule = cal.events[0].rule.as_ref().expect(rule);
        let mut calls = 0u32;
        instances(
            cal.events[0].start.at.to_secs(),
            rule,
            None,
            i64::MIN,
            i64::MAX,
            &mut |_| {
                calls += 1;
                true
            },
        );
        assert!((1..=MAX_STEPS * 7).contains(&calls));
        let series = Series::new(&cal.events, 0);
        let mut out = Vec::new();
        series.occurrences(secs(2026, 1, 1, 0, 0), secs(2027, 1, 1, 0, 0), 1000, &mut out);
        series.next(0, secs(2050, 1, 1, 0, 0));
    }
}

#[test]
fn until_on_the_events_own_clock() {
    // a written wall-clock UNTIL is compared as written, a UTC one is moved to the local clock first
    let cal = calendar(
        &[
            event("DTSTART:20260105T090000\r\nRRULE:FREQ=DAILY;UNTIL=20260107T090000"),
            event("DTSTART:20260105T090000\r\nRRULE:FREQ=DAILY;UNTIL=20260107T020000Z"),
        ]
        .concat(),
    );
    let count = |offset: i32, ev: usize| all(&cal, offset).iter().filter(|o| o.event == ev).count();
    assert_eq!(count(0, 0), 3);
    assert_eq!(count(0, 1), 2);
    assert_eq!(count(7 * 3600, 1), 3);
    // an UNTIL before the start does not hide the event: the start is always an occurrence
    let cal = calendar(&event(
        "DTSTART:20260105T090000\r\nRRULE:FREQ=DAILY;UNTIL=20260101T000000",
    ));
    assert_eq!(all(&cal, 0).len(), 1);
}
