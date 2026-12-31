//! Tests of the civil date math.

use calcore::date::{days_in_month, is_leap, weekday_of, Date, DateTime, Weekday, DAY};

fn d(y: u16, m: u8, day: u8) -> Date {
    Date::new(y, m, day).unwrap()
}

#[test]
fn known_day_numbers() {
    assert_eq!(d(1970, 1, 1).to_days(), 0);
    assert_eq!(d(1969, 12, 31).to_days(), -1);
    assert_eq!(d(2000, 1, 1).to_days(), 10_957);
    assert_eq!(d(2000, 3, 1).to_days(), 11_017);
    assert_eq!(d(2100, 1, 1).to_days(), 47_482);
    assert_eq!(d(1, 1, 1).to_days(), -719_162);
    assert_eq!(d(9999, 12, 31).to_days(), 2_932_896);
}

#[test]
fn every_day_1970_to_2099_round_trips_in_order() {
    let mut n = d(1970, 1, 1).to_days();
    let mut wd = Weekday::Thu.index();
    for y in 1970..=2099u16 {
        for m in 1..=12u8 {
            for day in 1..=days_in_month(y, m) {
                let date = d(y, m, day);
                assert_eq!(date.to_days(), n);
                assert_eq!(Date::from_days(n), date);
                assert_eq!(date.weekday().index(), wd);
                n += 1;
                wd = (wd + 1) % 7;
            }
        }
    }
    assert_eq!(n, d(2100, 1, 1).to_days());
}

#[test]
fn leap_years_and_month_lengths() {
    assert!(is_leap(2000) && is_leap(2024) && is_leap(2096));
    assert!(!is_leap(1900) && !is_leap(2100) && !is_leap(2026));
    assert_eq!(days_in_month(2024, 2), 29);
    assert_eq!(days_in_month(2026, 2), 28);
    assert_eq!(days_in_month(2026, 4), 30);
    assert_eq!(days_in_month(2026, 12), 31);
    assert_eq!(days_in_month(2026, 0), 0);
    assert_eq!(days_in_month(2026, 13), 0);
    assert_eq!((1..=12).map(|m| days_in_month(2026, m) as u32).sum::<u32>(), 365);
    assert_eq!((1..=12).map(|m| days_in_month(2028, m) as u32).sum::<u32>(), 366);
}

#[test]
fn dates_that_do_not_exist_are_refused() {
    assert!(Date::new(2025, 2, 29).is_none());
    assert!(Date::new(2026, 13, 1).is_none());
    assert!(Date::new(2026, 0, 1).is_none());
    assert!(Date::new(2026, 4, 31).is_none());
    assert!(Date::new(2026, 1, 0).is_none());
    assert!(Date::new(0, 1, 1).is_none());
    assert!(Date::new(10_000, 1, 1).is_none());
    assert!(DateTime::new(d(2026, 1, 1), 24, 0, 0).is_none());
    assert!(DateTime::new(d(2026, 1, 1), 0, 60, 0).is_none());
    assert_eq!(DateTime::new(d(2026, 1, 1), 23, 59, 60).unwrap().second, 59);
}

#[test]
fn weekdays() {
    assert_eq!(d(2026, 12, 24).weekday(), Weekday::Thu);
    assert_eq!(d(2000, 1, 1).weekday(), Weekday::Sat);
    assert_eq!(d(1997, 9, 2).weekday(), Weekday::Tue);
    assert_eq!(weekday_of(-1), Weekday::Wed);
    assert_eq!(Weekday::from_index(7), Weekday::Mon);
    assert_eq!(Weekday::Sun.days_after(Weekday::Mon), 6);
    assert_eq!(Weekday::Mon.days_after(Weekday::Sun), 1);
    assert_eq!(Weekday::Wed.days_after(Weekday::Wed), 0);
}

#[test]
fn adding_days_and_months() {
    assert_eq!(d(2026, 12, 31).add_days(1), d(2027, 1, 1));
    assert_eq!(d(2024, 3, 1).add_days(-1), d(2024, 2, 29));
    assert_eq!(d(2026, 1, 1).add_days(365), d(2027, 1, 1));
    assert_eq!(d(2026, 1, 31).add_months(1), d(2026, 2, 28));
    assert_eq!(d(2024, 1, 31).add_months(1), d(2024, 2, 29));
    assert_eq!(d(2026, 12, 15).add_months(1), d(2027, 1, 15));
    assert_eq!(d(2026, 1, 15).add_months(-1), d(2025, 12, 15));
    assert_eq!(d(2026, 3, 31).add_months(-13), d(2025, 2, 28));
    assert_eq!(d(2026, 5, 31).add_months(24), d(2028, 5, 31));
    // the ends of the range hold instead of wrapping
    assert_eq!(d(9999, 12, 31).add_days(10), d(9999, 12, 31));
    assert_eq!(d(1, 1, 1).add_days(-10), d(1, 1, 1));
    assert_eq!(d(9999, 6, 1).add_months(i32::MAX), d(9999, 12, 1));
    assert_eq!(d(1, 6, 1).add_months(i32::MIN), d(1, 1, 1));
    assert_eq!(Date::from_days(i32::MAX), d(9999, 12, 31));
    assert_eq!(Date::from_days(i32::MIN), d(1, 1, 1));
}

#[test]
fn weeks_start_on_monday() {
    assert_eq!(d(2026, 12, 24).week_start(), d(2026, 12, 21));
    assert_eq!(d(2026, 12, 21).week_start(), d(2026, 12, 21));
    assert_eq!(d(2026, 12, 27).week_start(), d(2026, 12, 21));
    assert_eq!(d(2027, 1, 1).week_start(), d(2026, 12, 28));
    assert_eq!(d(2026, 12, 24).month_start(), d(2026, 12, 1));
}

#[test]
fn iso_week_numbers() {
    assert_eq!(d(2026, 12, 24).iso_week(), (2026, 52));
    assert_eq!(d(2026, 1, 1).iso_week(), (2026, 1));
    assert_eq!(d(2021, 1, 1).iso_week(), (2020, 53));
    assert_eq!(d(2024, 12, 30).iso_week(), (2025, 1));
    assert_eq!(d(2027, 1, 3).iso_week(), (2026, 53));
    assert_eq!(d(2027, 1, 4).iso_week(), (2027, 1));
}

#[test]
fn seconds_round_trip() {
    let t = |y, m, day, h, mi, s| DateTime::new(d(y, m, day), h, mi, s).unwrap();
    assert_eq!(t(1970, 1, 1, 0, 0, 0).to_secs(), 0);
    assert_eq!(t(2000, 1, 1, 0, 0, 0).to_secs(), 946_684_800);
    assert_eq!(t(2038, 1, 19, 3, 14, 7).to_secs(), 2_147_483_647);
    assert_eq!(t(2100, 1, 1, 0, 0, 0).to_secs(), 4_102_444_800);
    assert_eq!(DateTime::from_secs(2_147_483_647), t(2038, 1, 19, 3, 14, 7));
    assert_eq!(DateTime::from_secs(-1), t(1969, 12, 31, 23, 59, 59));
    assert_eq!(DateTime::midnight(d(2026, 12, 24)).to_secs() % DAY, 0);
    for secs in (-5_000_000_000i64..5_000_000_000).step_by(987_654_321) {
        assert_eq!(DateTime::from_secs(secs).to_secs(), secs);
    }
    // outside the representable years the day is held, never a panic
    assert_eq!(DateTime::from_secs(i64::MAX).date, d(9999, 12, 31));
    assert_eq!(DateTime::from_secs(i64::MIN).date, d(1, 1, 1));
}

#[test]
fn ordering_is_chronological() {
    assert!(d(2026, 12, 24) < d(2027, 1, 1));
    assert!(d(2026, 2, 28) < d(2026, 3, 1));
    let a = DateTime::new(d(2026, 1, 1), 9, 0, 0).unwrap();
    let b = DateTime::new(d(2026, 1, 1), 10, 0, 0).unwrap();
    assert!(a < b && DateTime::midnight(d(2026, 1, 2)) > b);
}
