//! Alarm rules: the list the app keeps, the repeat text, when an alarm fires next.
//!
//! Weekdays are a mask as in the system's alarm table: bit 0 = Sunday ... bit 6 = Saturday; 0 = once.

use super::timefmt::DAY;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The system keeps 16 entries per app; one is the timer's.
pub const MAX_ALARMS: usize = 15;
/// Bytes; the label is the body of the notification.
pub const LABEL_MAX: usize = 40;
pub const SNOOZE_CHOICES: [u8; 3] = [5, 10, 15];
pub const EVERY_DAY: u8 = 0x7f;
pub const WEEKDAYS: u8 = 0x3e;
pub const WEEKEND: u8 = 0x41;
/// The order of the seven day toggles, Monday first, as mask bits, and their letters.
pub const DAY_ORDER: [u8; 7] = [1, 2, 3, 4, 5, 6, 0];
pub const DAY_LETTERS: [&str; 7] = ["M", "T", "W", "T", "F", "S", "S"];
const DAY_NAMES: [&str; 7] = ["Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"];

#[derive(Clone, PartialEq, Eq, Debug)]
pub struct AlarmItem {
    /// 1..=MAX_ALARMS; the system key is `alarm-<id>`.
    pub id: u8,
    pub hour: u8,
    pub minute: u8,
    pub weekdays: u8,
    pub snooze_min: u8,
    pub enabled: bool,
    /// For an alarm that rings once: the local time (seconds on the local clock) it was set for when it was
    /// switched on, 0 if the clock was not set then. Past that moment the alarm counts as rung and is off.
    pub once_at: i64,
    pub label: String,
}

impl AlarmItem {
    pub fn valid(&self) -> bool {
        (1..=MAX_ALARMS as u8).contains(&self.id)
            && self.hour < 24
            && self.minute < 60
            && self.weekdays <= EVERY_DAY
            && SNOOZE_CHOICES.contains(&self.snooze_min)
            && self.once_at >= 0
            && self.label.len() <= LABEL_MAX
            && !self.label.contains(['\n', '\r'])
    }

    /// Switch the alarm on as of `local_now` (seconds on the local clock, if the clock is set).
    pub fn arm(&mut self, local_now: Option<i64>) {
        self.enabled = true;
        self.once_at = match local_now {
            Some(now) if self.weekdays & EVERY_DAY == 0 => next_fire(now, self.hour, self.minute, 0),
            _ => 0,
        };
    }

    /// True for a once-only alarm whose moment has passed: it rang (or was missed) and is to be shown off.
    pub fn spent(&self, local_now: i64) -> bool {
        self.enabled && self.weekdays & EVERY_DAY == 0 && self.once_at != 0 && local_now >= self.once_at
    }

    /// The key of this alarm in the system's table: `[a-z0-9-]{1,31}`.
    pub fn key(&self) -> String {
        format!("alarm-{}", self.id)
    }
}

/// The alarm id in a system key (`alarm-3` gives 3); `None` for any other key, such as `timer`.
pub fn id_of_key(key: &str) -> Option<u8> {
    let digits = key.strip_prefix("alarm-")?;
    if digits.is_empty() || digits.len() > 2 || digits.starts_with('0') {
        return None;
    }
    digits
        .parse::<u8>()
        .ok()
        .filter(|id| (1..=MAX_ALARMS as u8).contains(id))
}

/// The lowest id no alarm uses, while there is room for one more.
pub fn free_id(items: &[AlarmItem]) -> Option<u8> {
    (1..=MAX_ALARMS as u8).find(|id| items.iter().all(|a| a.id != *id))
}

/// "Once", "Every day", "Weekdays", "Weekends" or the day names from Monday on: "Mon Wed Fri".
pub fn repeat_text(weekdays: u8) -> String {
    match weekdays & EVERY_DAY {
        0 => "Once".into(),
        EVERY_DAY => "Every day".into(),
        WEEKDAYS => "Weekdays".into(),
        WEEKEND => "Weekends".into(),
        mask => {
            let names: Vec<&str> = DAY_ORDER
                .iter()
                .filter(|d| mask & (1 << **d) != 0)
                .map(|d| DAY_NAMES[*d as usize])
                .collect();
            names.join(" ")
        }
    }
}

/// Keep what fits a label: one line, at most `LABEL_MAX` bytes, cut at a character boundary.
pub fn clean_label(text: &str) -> String {
    let line: String = text.trim().chars().filter(|c| !c.is_control()).collect();
    let mut n = line.len().min(LABEL_MAX);
    while !line.is_char_boundary(n) {
        n -= 1;
    }
    line[..n].trim_end().into()
}

/// Hour and minute typed into the two fields.
pub fn parse_time(hour: &str, minute: &str) -> Option<(u8, u8)> {
    let h = hour.trim().parse::<u8>().ok().filter(|h| *h < 24)?;
    let m = minute.trim().parse::<u8>().ok().filter(|m| *m < 60)?;
    Some((h, m))
}

/// When the alarm fires next, strictly after `local_now`. Both are seconds on the local clock (UTC plus
/// the zone's offset). A change of the offset in between (daylight saving) is not looked at: the system's
/// alarm table works that out when it arms the entry; this is for the status line.
pub fn next_fire(local_now: i64, hour: u8, minute: u8, weekdays: u8) -> i64 {
    let today = local_now.div_euclid(DAY);
    let at = hour as i64 * 3600 + minute as i64 * 60;
    for day in today..today + 8 {
        let weekday = (day + 4).rem_euclid(7); // 1970-01-01 was a Thursday
        if day * DAY + at > local_now && (weekdays & EVERY_DAY == 0 || weekdays & (1 << weekday) != 0) {
            return day * DAY + at;
        }
    }
    (today + 8) * DAY + at // not reached: one of eight days in a row matches every mask
}

/// The enabled alarm that fires first: its index and local fire time.
pub fn next_of(items: &[AlarmItem], local_now: i64) -> Option<(usize, i64)> {
    items
        .iter()
        .enumerate()
        .filter(|(_, a)| a.enabled)
        .filter(|(_, a)| !a.spent(local_now))
        .map(|(i, a)| (i, next_fire(local_now, a.hour, a.minute, a.weekdays)))
        .min_by_key(|(_, when)| *when)
}

/// When something rings next, on the local clock: the first enabled alarm, or the end of a pending snooze if
/// that comes sooner. `snooze_end` is what the system's alarm table says; a once-only alarm that is snoozed has
/// no time of its own left in the list.
pub fn next_ring(items: &[AlarmItem], local_now: i64, snooze_end: Option<i64>) -> Option<i64> {
    let scheduled = next_of(items, local_now).map(|(_, when)| when);
    scheduled
        .into_iter()
        .chain(snooze_end.filter(|end| *end > local_now))
        .min()
}

#[cfg(test)]
mod tests {
    use super::super::timefmt::days_from_civil;
    use super::*;

    fn item(id: u8, hour: u8, minute: u8, weekdays: u8, enabled: bool) -> AlarmItem {
        AlarmItem {
            id,
            hour,
            minute,
            weekdays,
            snooze_min: 10,
            enabled,
            once_at: 0,
            label: String::new(),
        }
    }

    /// Local seconds of a date in December 2026 (the 24th is a Thursday).
    fn dec(day: i64, hour: i64, minute: i64) -> i64 {
        days_from_civil(2026, 12, day) * DAY + hour * 3600 + minute * 60
    }

    #[test]
    fn keys() {
        assert_eq!(item(3, 7, 0, 0, true).key(), "alarm-3");
        assert_eq!(id_of_key("alarm-3"), Some(3));
        assert_eq!(id_of_key("alarm-15"), Some(15));
        for bad in [
            "alarm-0",
            "alarm-16",
            "alarm-03",
            "alarm-",
            "alarm-x",
            "timer",
            "alarm-100",
            "",
        ] {
            assert_eq!(id_of_key(bad), None, "{bad}");
        }
        let items = [item(1, 0, 0, 0, true), item(2, 0, 0, 0, true), item(4, 0, 0, 0, true)];
        assert_eq!(free_id(&items), Some(3));
        let full: Vec<AlarmItem> = (1..=MAX_ALARMS as u8).map(|id| item(id, 0, 0, 0, true)).collect();
        assert_eq!(free_id(&full), None);
    }

    #[test]
    fn repeat_texts() {
        assert_eq!(repeat_text(0), "Once");
        assert_eq!(repeat_text(EVERY_DAY), "Every day");
        assert_eq!(repeat_text(WEEKDAYS), "Weekdays");
        assert_eq!(repeat_text(WEEKEND), "Weekends");
        assert_eq!(repeat_text(0b0101010), "Mon Wed Fri");
        assert_eq!(repeat_text(0b0000011), "Mon Sun"); // Monday first, Sunday last
        assert_eq!(repeat_text(0b0000001), "Sun");
    }

    #[test]
    fn labels_and_fields() {
        assert_eq!(clean_label("  Wake up\n"), "Wake up");
        assert_eq!(clean_label("a\tb"), "ab");
        let long = "x".repeat(60);
        assert_eq!(clean_label(&long).len(), LABEL_MAX);
        let accents = "é".repeat(30); // 2 bytes each: cut at a character boundary
        assert_eq!(clean_label(&accents).len(), LABEL_MAX);
        let mixed = format!("a{}", "é".repeat(30));
        assert_eq!(clean_label(&mixed).len(), LABEL_MAX - 1);
        assert_eq!(parse_time("7", "05"), Some((7, 5)));
        assert_eq!(parse_time(" 23 ", "59"), Some((23, 59)));
        assert_eq!(parse_time("24", "0"), None);
        assert_eq!(parse_time("7", "60"), None);
        assert_eq!(parse_time("", "0"), None);
        assert!(item(1, 7, 0, WEEKDAYS, true).valid());
        assert!(!item(0, 7, 0, 0, true).valid());
        assert!(!item(1, 7, 0, 0x80, true).valid());
        assert!(!AlarmItem {
            snooze_min: 7,
            ..item(1, 7, 0, 0, true)
        }
        .valid());
    }

    #[test]
    fn once_fires_at_the_next_such_time() {
        assert_eq!(next_fire(dec(24, 6, 0), 7, 0, 0), dec(24, 7, 0));
        assert_eq!(next_fire(dec(24, 7, 0), 7, 0, 0), dec(25, 7, 0)); // strictly after now
        assert_eq!(next_fire(dec(24, 7, 0) - 1, 7, 0, 0), dec(24, 7, 0));
        assert_eq!(next_fire(dec(24, 23, 59), 0, 0, 0), dec(25, 0, 0));
    }

    #[test]
    fn repeating_skips_to_a_chosen_day() {
        // Thursday 24 December 2026
        assert_eq!(next_fire(dec(24, 8, 0), 7, 0, WEEKDAYS), dec(25, 7, 0)); // Friday
        assert_eq!(next_fire(dec(25, 8, 0), 7, 0, WEEKDAYS), dec(28, 7, 0)); // over the weekend to Monday
        assert_eq!(next_fire(dec(24, 8, 0), 7, 0, WEEKEND), dec(26, 7, 0)); // Saturday
        assert_eq!(next_fire(dec(24, 8, 0), 7, 0, 1 << 4), dec(31, 7, 0)); // Thursdays only: a week on
        assert_eq!(next_fire(dec(24, 6, 0), 7, 0, 1 << 4), dec(24, 7, 0));
        assert_eq!(next_fire(dec(24, 8, 0), 7, 0, EVERY_DAY), dec(25, 7, 0));
    }

    #[test]
    fn a_once_alarm_is_spent_after_its_moment() {
        let mut a = item(1, 7, 0, 0, false);
        a.arm(Some(dec(24, 6, 0)));
        assert_eq!((a.enabled, a.once_at), (true, dec(24, 7, 0)));
        assert!(!a.spent(dec(24, 7, 0) - 1));
        assert!(a.spent(dec(24, 7, 0)));
        assert_eq!(next_of(&[a.clone()], dec(24, 7, 30)), None); // not offered as the next alarm
        a.arm(None); // no clock: nothing to compare with later
        assert_eq!(a.once_at, 0);
        assert!(!a.spent(dec(30, 0, 0)));
        let mut weekly = item(2, 7, 0, WEEKDAYS, false);
        weekly.arm(Some(dec(24, 6, 0)));
        assert_eq!(weekly.once_at, 0);
        assert!(!weekly.spent(dec(30, 0, 0)));
    }

    #[test]
    fn next_of_ignores_alarms_that_are_off() {
        let items = [
            item(1, 6, 0, 0, false),
            item(2, 9, 30, 0, true),
            item(3, 7, 0, WEEKEND, true),
        ];
        assert_eq!(next_of(&items, dec(24, 8, 0)), Some((1, dec(24, 9, 30))));
        assert_eq!(next_of(&items, dec(24, 10, 0)), Some((1, dec(25, 9, 30))));
        assert_eq!(next_of(&items[..1], dec(24, 8, 0)), None);
        assert_eq!(next_of(&[], 0), None);
    }

    #[test]
    fn a_pending_snooze_counts_as_the_next_ring() {
        let now = days_from_civil(2026, 12, 25) * DAY + 14 * 3600 + 31 * 60;
        // a once-only alarm of 14:30 that was snoozed: its own moment has passed
        let once = AlarmItem {
            id: 1,
            hour: 14,
            minute: 30,
            weekdays: 0,
            snooze_min: 5,
            enabled: true,
            once_at: now - 60,
            label: String::new(),
        };
        let later = AlarmItem {
            id: 2,
            hour: 22,
            minute: 30,
            weekdays: EVERY_DAY,
            once_at: 0,
            ..once.clone()
        };
        let items = [once, later];
        assert_eq!(next_ring(&items, now, Some(now + 240)), Some(now + 240));
        assert_eq!(next_ring(&items, now, None), Some(now - 60 + 8 * 3600));
        assert_eq!(next_ring(&items, now, Some(now + 12 * 3600)), Some(now - 60 + 8 * 3600));
        assert_eq!(next_ring(&items[..1], now, Some(now + 240)), Some(now + 240));
        assert_eq!(next_ring(&items[..1], now, Some(now)), None);
    }
}
