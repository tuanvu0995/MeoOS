//! Time arithmetic and the texts Clock shows. Integers only.

use alloc::format;
use alloc::string::String;

pub const DAY: i64 = 86_400;
pub const WEEKDAYS: [&str; 7] = ["Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"];
pub const MONTHS: [&str; 12] = [
    "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
];

/// A date and time of day on some clock, with the number of its day (days since 1970-01-01).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Civil {
    pub year: i64,
    pub month: u8,
    pub day: u8,
    /// 0 = Sunday
    pub weekday: u8,
    pub hour: u8,
    pub minute: u8,
    pub second: u8,
    pub day_number: i64,
}

/// Days since 1970-01-01 of a date, proleptic Gregorian.
pub fn days_from_civil(year: i64, month: i64, day: i64) -> i64 {
    let y = if month <= 2 { year - 1 } else { year };
    let (era, yoe) = (y.div_euclid(400), y.rem_euclid(400));
    let doy = (153 * (if month > 2 { month - 3 } else { month + 9 }) + 2) / 5 + day - 1;
    era * 146_097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719_468
}

/// The clock reading `seconds` after 1970-01-01 00:00 on that same clock (pass UTC plus the zone's offset
/// for a local time).
pub fn civil(seconds: i64) -> Civil {
    let (days, rem) = (seconds.div_euclid(DAY), seconds.rem_euclid(DAY));
    let z = days + 719_468;
    let (era, doe) = (z.div_euclid(146_097), z.rem_euclid(146_097));
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let month = if mp < 10 { mp + 3 } else { mp - 9 };
    Civil {
        year: yoe + era * 400 + (month <= 2) as i64,
        month: month as u8,
        day: (doy - (153 * mp + 2) / 5 + 1) as u8,
        weekday: (days + 4).rem_euclid(7) as u8, // 1970-01-01 was a Thursday
        hour: (rem / 3600) as u8,
        minute: (rem / 60 % 60) as u8,
        second: (rem % 60) as u8,
        day_number: days,
    }
}

/// "07:05"
pub fn hm(hour: u8, minute: u8) -> String {
    format!("{:02}:{:02}", hour, minute)
}

/// "07:05:09"
pub fn hms(c: &Civil) -> String {
    format!("{:02}:{:02}:{:02}", c.hour, c.minute, c.second)
}

/// "Thu 24 Dec 2026"
pub fn date_line(c: &Civil) -> String {
    let month = MONTHS[(c.month as usize).clamp(1, 12) - 1];
    format!("{} {} {} {}", WEEKDAYS[c.weekday as usize % 7], c.day, month, c.year)
}

/// A remaining time for the big timer digits: "05:00", "1:05:00". Rounds up, so the display reaches
/// "00:00" only when nothing is left.
pub fn countdown(left_ms: u64) -> String {
    let s = (left_ms + 999) / 1000;
    match s / 3600 {
        0 => format!("{:02}:{:02}", s / 60, s % 60),
        h => format!("{}:{:02}:{:02}", h, s / 60 % 60, s % 60),
    }
}

/// A stopwatch reading: "01:23.4" (tenths, while running) or "01:23.45" (hundredths); "1:01:23.4" from an
/// hour on.
pub fn stopwatch(ms: u64, hundredths: bool) -> String {
    let s = ms / 1000;
    let head = match s / 3600 {
        0 => format!("{:02}:{:02}", s / 60, s % 60),
        h => format!("{}:{:02}:{:02}", h, s / 60 % 60, s % 60),
    };
    if hundredths {
        format!("{}.{:02}", head, ms % 1000 / 10)
    } else {
        format!("{}.{}", head, ms % 1000 / 100)
    }
}

/// A time in the lap table: hundredths, without a leading zero on the minutes: "0:38.52", "1:21.71".
pub fn lap(ms: u64) -> String {
    let full = stopwatch(ms, true);
    match full.strip_prefix('0') {
        Some(rest) => rest.into(),
        None => full,
    }
}

/// A length of time in words, for a notification or a status bar: "45s", "5m", "1h 30m", "2d 3h".
pub fn span(seconds: u64) -> String {
    let (d, h, m, s) = (seconds / 86_400, seconds / 3600 % 24, seconds / 60 % 60, seconds % 60);
    match (d, h, m, s) {
        (0, 0, 0, s) => format!("{}s", s),
        (0, 0, m, 0) => format!("{}m", m),
        (0, 0, m, s) => format!("{}m {:02}s", m, s),
        (0, h, 0, _) => format!("{}h", h),
        (0, h, m, _) => format!("{}h {:02}m", h, m),
        (d, 0, _, _) => format!("{}d", d),
        (d, h, _, _) => format!("{}d {}h", d, h),
    }
}

/// How far another zone is from the local one: "+2h", "-15h", "+5.5h", "+5.75h"; empty for the same time.
pub fn offset_text(diff_seconds: i32) -> String {
    if diff_seconds == 0 {
        return String::new();
    }
    let sign = if diff_seconds < 0 { '-' } else { '+' };
    let minutes = diff_seconds.unsigned_abs() / 60;
    match minutes % 60 {
        0 => format!("{}{}h", sign, minutes / 60),
        30 => format!("{}{}.5h", sign, minutes / 60),
        15 => format!("{}{}.25h", sign, minutes / 60),
        45 => format!("{}{}.75h", sign, minutes / 60),
        m => format!("{}{}h{:02}", sign, minutes / 60, m),
    }
}

/// The day of another clock seen from the local one: "", "Yesterday" or "Tomorrow".
pub fn day_label(local_day: i64, other_day: i64) -> &'static str {
    match other_day - local_day {
        d if d < 0 => "Yesterday",
        0 => "",
        _ => "Tomorrow",
    }
}

/// A duration of the timer: "45s", "5m 00s", and as `span` from an hour on.
pub fn duration(seconds: u32) -> String {
    match seconds {
        0..=59 => format!("{}s", seconds),
        60..=3599 => format!("{}m {:02}s", seconds / 60, seconds % 60),
        _ => span(seconds as u64),
    }
}

/// The local date and time in the system's own text form, "Fri Dec 18 10:53:02 +07 2026", as seconds on
/// the local clock. This is how Clock learns the offset the system itself goes by (the
/// kernel's zone, which the bar and `date` show).
pub fn parse_system_time(text: &str) -> Option<i64> {
    let mut f = text.split_ascii_whitespace();
    let (_weekday, month, day, clock, _zone, year) = (f.next()?, f.next()?, f.next()?, f.next()?, f.next()?, f.next()?);
    let month = MONTHS.iter().position(|m| *m == month)? as i64 + 1;
    let mut c = clock.split(':');
    let (h, m, s) = (
        c.next()?.parse::<i64>().ok()?,
        c.next()?.parse::<i64>().ok()?,
        c.next()?.parse::<i64>().ok()?,
    );
    let (day, year) = (day.parse::<i64>().ok()?, year.parse::<i64>().ok()?);
    if !(1..=31).contains(&day) || h > 23 || m > 59 || s > 59 || c.next().is_some() {
        return None;
    }
    Some(days_from_civil(year, month, day) * DAY + h * 3600 + m * 60 + s)
}

/// The system zone's offset from UTC, from the system's text for the instant `utc`. Rounded to a minute,
/// since the two readings can be a second apart.
pub fn system_offset(local_text: &str, utc: u32) -> Option<i32> {
    let diff = parse_system_time(local_text)? - utc as i64;
    let rounded = (diff + if diff < 0 { -30 } else { 30 }) / 60 * 60;
    if rounded.abs() <= 16 * 3600 {
        Some(rounded as i32)
    } else {
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn civil_dates() {
        let c = civil(1_798_098_000 + 7 * 3600); // 2026-12-24 07:40:00 UTC, in +07:00
        assert_eq!(
            (c.year, c.month, c.day, c.weekday, c.hour, c.minute, c.second),
            (2026, 12, 24, 4, 14, 40, 0)
        );
        assert_eq!(date_line(&c), "Thu 24 Dec 2026");
        assert_eq!(hms(&c), "14:40:00");
        assert_eq!(civil(0).weekday, 4);
        assert_eq!(civil(-1).day_number, -1);
        assert_eq!((civil(951_782_400).month, civil(951_782_400).day), (2, 29)); // 2000-02-29
        for days in [-800_000i64, -1, 0, 11_016, 20_000, 50_000] {
            let c = civil(days * DAY);
            assert_eq!(days_from_civil(c.year, c.month as i64, c.day as i64), days);
        }
    }

    #[test]
    fn readings() {
        assert_eq!(hm(7, 5), "07:05");
        assert_eq!(countdown(300_000), "05:00");
        assert_eq!(countdown(299_001), "05:00");
        assert_eq!(countdown(1), "00:01");
        assert_eq!(countdown(0), "00:00");
        assert_eq!(countdown(3_900_000), "1:05:00");
        assert_eq!(stopwatch(83_456, false), "01:23.4");
        assert_eq!(stopwatch(83_456, true), "01:23.45");
        assert_eq!(stopwatch(3_683_400, false), "1:01:23.4");
        assert_eq!(stopwatch(0, true), "00:00.00");
    }

    #[test]
    fn spans() {
        assert_eq!(span(45), "45s");
        assert_eq!(span(300), "5m");
        assert_eq!(span(90), "1m 30s");
        assert_eq!(span(3780), "1h 03m");
        assert_eq!(span(7200), "2h");
        assert_eq!(span(183_600), "2d 3h");
        assert_eq!(span(86_400), "1d");
    }

    #[test]
    fn lap_times() {
        assert_eq!(lap(38_520), "0:38.52");
        assert_eq!(lap(81_710), "1:21.71");
        assert_eq!(lap(601_000), "10:01.00");
    }

    #[test]
    fn duration_of_the_timer() {
        assert_eq!(duration(45), "45s");
        assert_eq!(duration(300), "5m 00s");
        assert_eq!(duration(3_900), "1h 05m");
    }

    #[test]
    fn system_text() {
        let utc = 1_797_565_982; // 2026-12-18 03:53:02 UTC
        assert_eq!(
            parse_system_time("Fri Dec 18 10:53:02 +07 2026"),
            Some(utc as i64 + 25_200)
        );
        assert_eq!(system_offset("Fri Dec 18 10:53:02 +07 2026", utc), Some(25_200));
        assert_eq!(system_offset("Fri Dec 18 10:53:03 +07 2026", utc), Some(25_200)); // a second later
        assert_eq!(system_offset("Fri Dec 18 03:53:02 UTC 2026", utc), Some(0));
        assert_eq!(system_offset("Fri Dec 18 00:23:02 -0330 2026", utc), Some(-12_600));
        assert_eq!(system_offset("Fri Dec 18 10:53 +07 2026", utc), None);
        assert_eq!(system_offset("", utc), None);
        assert_eq!(system_offset("Fri Dec 18 10:53:02 +07 2031", utc), None);
    }
}
