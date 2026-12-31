//! Automatic cleaning: what the `trash-clean` program decides (apps/trashclean.rs runs it). Kept here so
//! that the host tests reach it. The rule: when the setting is on and the clock can be trusted, items
//! deleted more than `KEEP_DAYS` days ago are removed for good; in every case of doubt nothing is removed.

use super::{info, Result, Storage, Trash};

/// The setting that switches automatic cleaning on (boolean; the default is in kernel/settings.c).
pub const SETTING: &str = "trash.autoclean";
/// Items stay this many days. An item deleted exactly this long ago stays; one second more and it goes.
pub const KEEP_DAYS: u32 = 30;
/// The oldest time any clock is believed (`TIME_MIN_SANE` in include/clock.h, 2025-01-01), used when the
/// build date cannot be read.
const MIN_SANE: u32 = 1_735_689_600;
const SECS_PER_DAY: u32 = 86_400;

/// What the system knows about the time.
pub struct Clock<'a> {
    /// UTC in seconds since 1970; 0 while the clock is not set (`time_now()`).
    pub utc: u32,
    /// The `time.zone` setting: `+HH:MM`, `-HH:MM` or `UTC`.
    pub zone: &'a str,
    /// The compiler's date of the build, `Mmm DD YYYY` (`sys::build_date()`).
    pub build_date: &'a str,
}

/// Remove what automatic cleaning should remove now and return how many items went. Does nothing and
/// returns 0 when the setting is off, the clock is not set, or the clock is before the build of this
/// system (it is wrong then); items of unknown age are never touched. Safe to stop and to run again.
pub fn auto_clean<F: Storage>(trash: &Trash<F>, enabled: bool, clock: &Clock) -> Result<usize> {
    if !enabled || clock.utc == 0 {
        return Ok(0);
    }
    let now = clock.utc.saturating_add_signed(zone_seconds(clock.zone).unwrap_or(0));
    trash.purge(now, KEEP_DAYS, build_time(clock.build_date))
}

/// Seconds east of UTC for a zone as the system writes it: `UTC`, `+HH:MM`, `-HH:MM`, also `+HHMM` and
/// `+HH`. `None` for anything else.
pub fn zone_seconds(zone: &str) -> Option<i32> {
    let zone = zone.trim();
    if zone == "UTC" {
        return Some(0);
    }
    let sign = match zone.as_bytes().first()? {
        b'+' => 1,
        b'-' => -1,
        _ => return None,
    };
    let digits = zone[1..].replacen(':', "", 1);
    if !(digits.len() == 2 || digits.len() == 4) || !digits.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let (hh, mm) = (
        digits[..2].parse::<i32>().ok()?,
        digits[2..].parse::<i32>().unwrap_or(0),
    );
    (hh <= 14 && mm <= 59).then_some(sign * (hh * 3600 + mm * 60))
}

/// The earliest time a right clock can show: midnight of the day before the build (the day before because
/// the compiler's date is local time of the build machine, and the dates it is compared with are local
/// time here). `MIN_SANE` when the text is not a date.
pub fn build_time(date: &str) -> u32 {
    const MONTHS: &str = "JanFebMarAprMayJunJulAugSepOctNovDec";
    let mut parts = date.split_whitespace();
    let (Some(month), Some(day), Some(year)) = (parts.next(), parts.next(), parts.next()) else {
        return MIN_SANE;
    };
    let month = (0..12)
        .find(|m| MONTHS.get(m * 3..m * 3 + 3) == Some(month))
        .map(|m| m + 1);
    let midnight = month.and_then(|m| info::parse_date(&alloc::format!("{year:0>4}-{m:02}-{day:0>2}T00:00:00")));
    midnight
        .filter(|&t| t >= MIN_SANE + SECS_PER_DAY)
        .map_or(MIN_SANE, |t| t - SECS_PER_DAY)
}
