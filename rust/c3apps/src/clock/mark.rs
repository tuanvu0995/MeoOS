//! Start marks: how the stopwatch and the timer keep running while the window is closed.
//!
//! Nothing counts ticks. A running stopwatch is a mark on the system's monotonic clock; the reading is
//! "now minus the mark", worked out whenever it is shown. The mark is written to the data file together
//! with the UTC time the system started (as far as the app can tell), which names the boot it belongs to:
//!
//! - same boot: the monotonic clock still means the same thing, the mark is used as it is;
//! - another boot, clock known both times: the mark is turned into a UTC instant, so the stopwatch has
//!   run through the restart;
//! - the clock was unknown when the mark was saved, or is unknown now: the boot cannot be told, and the
//!   mark is dropped rather than trusted.

/// One reading of the two clocks.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Now {
    /// Milliseconds since the system started (wraps after 49 days).
    pub mono_ms: u32,
    /// Seconds since 1970 UTC, if the clock is set.
    pub utc: Option<u32>,
}

/// Two readings of the boot time may differ by this many seconds and still mean the same boot.
const BOOT_SLACK: u32 = 3;

impl Now {
    /// When the system started, in UTC seconds; 0 if the clock is not set.
    pub fn boot_utc(&self) -> u32 {
        self.utc.map_or(0, |utc| utc.saturating_sub(self.mono_ms / 1000))
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Mark {
    pub mono_ms: u32,
    /// `Now::boot_utc` when the mark was made; 0 = not known.
    pub boot_utc: u32,
    /// Made while this run of the app was up, so it certainly belongs to this boot. Never saved.
    pub live: bool,
}

impl Mark {
    pub fn new(now: &Now) -> Mark {
        Mark {
            mono_ms: now.mono_ms,
            boot_utc: now.boot_utc(),
            live: true,
        }
    }

    /// A mark read back from the data file.
    pub fn saved(mono_ms: u32, boot_utc: u32) -> Mark {
        Mark {
            mono_ms,
            boot_utc,
            live: false,
        }
    }

    /// Milliseconds from the mark to `now`; `None` if the mark cannot be placed (see the module text).
    pub fn elapsed_ms(&self, now: &Now) -> Option<u64> {
        let boot = now.boot_utc();
        if self.live || (self.boot_utc != 0 && boot != 0 && self.boot_utc.abs_diff(boot) <= BOOT_SLACK) {
            return Some(now.mono_ms.wrapping_sub(self.mono_ms) as u64);
        }
        if self.boot_utc == 0 || boot == 0 {
            return None;
        }
        let made = self.boot_utc as u64 * 1000 + self.mono_ms as u64;
        let current = boot as u64 * 1000 + now.mono_ms as u64;
        current.checked_sub(made)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const BOOT: u32 = 1_798_000_000;

    fn at(mono_ms: u32, boot: Option<u32>) -> Now {
        Now {
            mono_ms,
            utc: boot.map(|b| b + mono_ms / 1000),
        }
    }

    #[test]
    fn live_mark_needs_no_clock() {
        let m = Mark::new(&at(5_000, None));
        assert_eq!(m.elapsed_ms(&at(7_500, None)), Some(2_500));
        assert_eq!(m.elapsed_ms(&at(7_500, Some(BOOT))), Some(2_500)); // the clock appeared meanwhile
    }

    #[test]
    fn monotonic_clock_wraps() {
        let m = Mark::new(&at(u32::MAX - 999, None));
        assert_eq!(m.elapsed_ms(&at(1_000, None)), Some(2_000));
    }

    #[test]
    fn saved_mark_same_boot() {
        let m = Mark::saved(5_000, BOOT);
        assert_eq!(m.elapsed_ms(&at(65_000, Some(BOOT))), Some(60_000));
        assert_eq!(m.elapsed_ms(&at(65_000, Some(BOOT + 2))), Some(60_000)); // boot time read a little differently
    }

    #[test]
    fn saved_mark_other_boot_runs_through_the_restart() {
        let m = Mark::saved(5_000, BOOT); // made 5 s after the first boot
        let later = at(10_000, Some(BOOT + 600)); // 10 s into a boot that started 10 minutes later
        assert_eq!(m.elapsed_ms(&later), Some(605_000));
        assert_eq!(m.elapsed_ms(&at(1_000, Some(BOOT - 600))), None); // the clock went back before the mark
    }

    #[test]
    fn saved_mark_without_a_clock_is_dropped() {
        assert_eq!(Mark::saved(5_000, 0).elapsed_ms(&at(9_000, Some(BOOT))), None);
        assert_eq!(Mark::saved(5_000, BOOT).elapsed_ms(&at(9_000, None)), None);
        assert_eq!(Mark::saved(5_000, 0).elapsed_ms(&at(9_000, None)), None);
    }
}
