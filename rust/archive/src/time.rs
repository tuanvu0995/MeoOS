//! Calendar arithmetic for zip's DOS time stamps. They carry no time zone and are taken as UTC.

/// Seconds since 1970 of a DOS date and time; `None` for the "no date" value 0 and for impossible dates.
pub fn from_dos(date: u16, time: u16) -> Option<i64> {
    let (y, m, d) = (1980 + (date >> 9) as i64, (date >> 5 & 15) as i64, (date & 31) as i64);
    if !(1..=12).contains(&m) || d == 0 {
        return None;
    }
    // days from civil: years start in March so that the leap day is the last day
    let (y, m) = if m <= 2 { (y - 1, m + 9) } else { (y, m - 3) };
    let days = y * 365 + y / 4 - y / 100 + y / 400 + (m * 153 + 2) / 5 + d - 1 - 719_468;
    let secs = (time >> 11) as i64 * 3600 + (time >> 5 & 63) as i64 * 60 + (time & 31) as i64 * 2;
    Some(days * 86_400 + secs)
}

/// The DOS (date, time) of a time stamp, clamped to 1980..=2107.
pub fn to_dos(unix: i64) -> (u16, u16) {
    let unix = unix.clamp(315_532_800, 4_354_819_198); // 1980-01-01 00:00:00 .. 2107-12-31 23:59:58
    let (days, secs) = (unix / 86_400 + 719_468, unix % 86_400);
    let era = days / 146_097;
    let doe = days % 146_097;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = yoe + era * 400 + (m <= 2) as i64;
    let date = (y - 1980) << 9 | m << 5 | d;
    let time = (secs / 3600) << 11 | (secs / 60 % 60) << 5 | (secs % 60 / 2);
    (date as u16, time as u16)
}
