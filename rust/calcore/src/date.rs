//! Civil date math on the proleptic Gregorian calendar, in integers only. A day is counted from 1970-01-01
//! (day 0); a time is seconds from 1970-01-01 00:00:00 with every day 86,400 s long (no leap seconds), which
//! is what the system clock reports. Years 1 to 9999 are representable so that foreign files keep their
//! dates; the app shows 1970 to 2099.

/// Seconds in a day.
pub const DAY: i64 = 86_400;
/// First and last year the app's views show.
pub const VIEW_YEARS: (u16, u16) = (1970, 2099);

const MIN_DAYS: i32 = -719_162; // 0001-01-01
/// Day number of 9999-12-31, the last date.
pub const MAX_DAYS: i32 = 2_932_896;

/// Day of the week; the week starts on Monday.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub enum Weekday {
    Mon,
    Tue,
    Wed,
    Thu,
    Fri,
    Sat,
    Sun,
}

impl Weekday {
    const ALL: [Weekday; 7] = [
        Weekday::Mon,
        Weekday::Tue,
        Weekday::Wed,
        Weekday::Thu,
        Weekday::Fri,
        Weekday::Sat,
        Weekday::Sun,
    ];

    /// Monday = 0 ... Sunday = 6.
    pub fn index(self) -> u8 {
        self as u8
    }

    /// The weekday with that index; the index wraps (7 is Monday again).
    pub fn from_index(i: u8) -> Weekday {
        Self::ALL[(i % 7) as usize]
    }

    /// Days from `first` forward to this weekday, 0 to 6.
    pub fn days_after(self, first: Weekday) -> u8 {
        (self.index() + 7 - first.index()) % 7
    }
}

/// True for a leap year.
pub fn is_leap(year: u16) -> bool {
    (year.is_multiple_of(4) && !year.is_multiple_of(100)) || year.is_multiple_of(400)
}

/// Days in a month (1 to 12); 0 for a month that does not exist.
pub fn days_in_month(year: u16, month: u8) -> u8 {
    match month {
        1 | 3 | 5 | 7 | 8 | 10 | 12 => 31,
        4 | 6 | 9 | 11 => 30,
        2 if is_leap(year) => 29,
        2 => 28,
        _ => 0,
    }
}

/// A calendar date. Ordering is chronological.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub struct Date {
    pub year: u16,
    pub month: u8,
    pub day: u8,
}

impl Date {
    /// A date that exists, or `None` (year 1 to 9999).
    pub fn new(year: u16, month: u8, day: u8) -> Option<Date> {
        let ok = (1..=9999).contains(&year) && day >= 1 && day <= days_in_month(year, month);
        ok.then_some(Date { year, month, day })
    }

    /// Days since 1970-01-01 (negative before it).
    pub fn to_days(self) -> i32 {
        // days_from_civil, with the year starting in March so that the leap day is the last day
        let y = self.year as i32 - (self.month <= 2) as i32;
        let era = y.div_euclid(400);
        let yoe = y.rem_euclid(400);
        let mp = (self.month as i32 + 9) % 12;
        let doy = (153 * mp + 2) / 5 + self.day as i32 - 1;
        let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        era * 146_097 + doe - 719_468
    }

    /// The date of a day number; numbers outside years 1 to 9999 give the first or last date.
    pub fn from_days(days: i32) -> Date {
        let z = days.clamp(MIN_DAYS, MAX_DAYS) + 719_468;
        let era = z.div_euclid(146_097);
        let doe = z.rem_euclid(146_097);
        let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
        let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        let mp = (5 * doy + 2) / 153;
        let day = (doy - (153 * mp + 2) / 5 + 1) as u8;
        let month = if mp < 10 { mp + 3 } else { mp - 9 } as u8;
        let year = (yoe + era * 400 + (month <= 2) as i32) as u16;
        Date { year, month, day }
    }

    /// Day of the week.
    pub fn weekday(self) -> Weekday {
        weekday_of(self.to_days())
    }

    /// The date `n` days later (earlier when negative), kept inside years 1 to 9999.
    pub fn add_days(self, n: i32) -> Date {
        Date::from_days(self.to_days().saturating_add(n))
    }

    /// The same day `n` months later (earlier when negative); a day the target month lacks becomes its last
    /// day (January 31 plus one month is the last day of February).
    pub fn add_months(self, n: i32) -> Date {
        let months = (self.year as i32 * 12 + self.month as i32 - 1)
            .saturating_add(n)
            .clamp(12, 9999 * 12 + 11);
        let (year, month) = ((months / 12) as u16, (months % 12 + 1) as u8);
        Date {
            year,
            month,
            day: self.day.min(days_in_month(year, month)),
        }
    }

    /// The Monday of this date's week.
    pub fn week_start(self) -> Date {
        self.add_days(-(self.weekday().index() as i32))
    }

    /// The first day of this date's month.
    pub fn month_start(self) -> Date {
        Date { day: 1, ..self }
    }

    /// ISO 8601 week: the year the week belongs to and its number (1 to 53).
    pub fn iso_week(self) -> (u16, u8) {
        let thursday = self.week_start().add_days(3);
        let first = Date {
            year: thursday.year,
            month: 1,
            day: 1,
        };
        (thursday.year, ((thursday.to_days() - first.to_days()) / 7 + 1) as u8)
    }
}

/// Day of the week of a day number.
pub fn weekday_of(days: i32) -> Weekday {
    Weekday::from_index((days as i64 + 3).rem_euclid(7) as u8) // 1970-01-01 was a Thursday
}

/// A date with a time of day, without a time zone. Ordering is chronological.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub struct DateTime {
    pub date: Date,
    pub hour: u8,
    pub minute: u8,
    pub second: u8,
}

impl DateTime {
    /// A time that exists, or `None`. Second 60 (a leap second in a foreign file) is read as 59.
    pub fn new(date: Date, hour: u8, minute: u8, second: u8) -> Option<DateTime> {
        (hour < 24 && minute < 60 && second <= 60).then_some(DateTime {
            date,
            hour,
            minute,
            second: second.min(59),
        })
    }

    /// Midnight at the start of `date`.
    pub fn midnight(date: Date) -> DateTime {
        DateTime {
            date,
            hour: 0,
            minute: 0,
            second: 0,
        }
    }

    /// Seconds since 1970-01-01 00:00:00 on the same clock.
    pub fn to_secs(self) -> i64 {
        self.date.to_days() as i64 * DAY + self.hour as i64 * 3600 + self.minute as i64 * 60 + self.second as i64
    }

    /// The time of a second count; counts outside years 1 to 9999 give the first or last day.
    pub fn from_secs(secs: i64) -> DateTime {
        let days = secs.div_euclid(DAY).clamp(MIN_DAYS as i64, MAX_DAYS as i64) as i32;
        let s = secs.rem_euclid(DAY) as u32;
        DateTime {
            date: Date::from_days(days),
            hour: (s / 3600) as u8,
            minute: (s / 60 % 60) as u8,
            second: (s % 60) as u8,
        }
    }
}
