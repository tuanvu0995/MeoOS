//! Countdown timer state. One timer.

use super::mark::{Mark, Now};

/// 99:59:59
pub const MAX_SECONDS: u32 = 99 * 3600 + 59 * 60 + 59;
pub const PRESETS: [(&str, u32); 5] = [("1m", 60), ("5m", 300), ("10m", 600), ("15m", 900), ("30m", 1800)];

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum State {
    Idle,
    /// `left_ms` was left at `mark`.
    Running {
        mark: Mark,
        left_ms: u64,
    },
    Paused {
        left_ms: u64,
    },
    /// Ran out; stays until Reset or a new Start.
    Done,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Timer {
    pub duration_s: u32,
    pub state: State,
}

impl Default for Timer {
    fn default() -> Timer {
        Timer {
            duration_s: 300,
            state: State::Idle,
        }
    }
}

/// Hours, minutes and seconds typed into the three fields. `None` unless all are numbers in range and the
/// sum is between one second and `MAX_SECONDS`. An empty field counts as 0.
pub fn parse_duration(h: &str, m: &str, s: &str) -> Option<u32> {
    let field = |text: &str, max: u32| match text.trim() {
        "" => Some(0),
        t => t.parse::<u32>().ok().filter(|v| *v <= max),
    };
    let total = field(h, 99)? * 3600 + field(m, 59)? * 60 + field(s, 59)?;
    (total >= 1).then_some(total)
}

impl Timer {
    pub fn running(&self) -> bool {
        matches!(self.state, State::Running { .. })
    }

    pub fn remaining_ms(&self, now: &Now) -> u64 {
        match self.state {
            State::Idle => self.duration_s as u64 * 1000,
            State::Running { mark, left_ms } => left_ms.saturating_sub(mark.elapsed_ms(now).unwrap_or(0)),
            State::Paused { left_ms } => left_ms,
            State::Done => 0,
        }
    }

    /// How much has run down, 0 to 100.
    pub fn percent(&self, now: &Now) -> i32 {
        let total = (self.duration_s as u64 * 1000).max(1);
        (100 - (self.remaining_ms(now).min(total) * 100 / total)) as i32
    }

    /// Start from the full duration, or continue after a pause. Returns the seconds it will run, rounded
    /// up, for the system's alarm.
    pub fn start(&mut self, now: &Now) -> u32 {
        let left_ms = match self.state {
            State::Paused { left_ms } => left_ms,
            State::Running { .. } => return ((self.remaining_ms(now) + 999) / 1000) as u32,
            State::Idle | State::Done => self.duration_s as u64 * 1000,
        };
        self.state = State::Running {
            mark: Mark::new(now),
            left_ms,
        };
        ((left_ms + 999) / 1000) as u32
    }

    pub fn pause(&mut self, now: &Now) {
        if self.running() {
            self.state = State::Paused {
                left_ms: self.remaining_ms(now),
            };
        }
    }

    pub fn reset(&mut self) {
        self.state = State::Idle;
    }

    /// A new duration; only while idle or done.
    pub fn set_duration(&mut self, seconds: u32) -> bool {
        if matches!(self.state, State::Idle | State::Done) && (1..=MAX_SECONDS).contains(&seconds) {
            *self = Timer {
                duration_s: seconds,
                state: State::Idle,
            };
            return true;
        }
        false
    }

    /// Call on every frame. True in the one call in which a running timer reaches zero.
    pub fn tick(&mut self, now: &Now) -> bool {
        if self.running() && self.remaining_ms(now) == 0 {
            self.state = State::Done;
            return true;
        }
        false
    }

    /// After loading: a running timer whose mark cannot be placed any more is shown as paused with what
    /// was left when it was started. (The system's own alarm for it is not affected.)
    pub fn restore(&mut self, now: &Now) {
        if let State::Running { mark, left_ms } = self.state {
            if mark.elapsed_ms(now).is_none() {
                self.state = State::Paused { left_ms };
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn at(mono_ms: u32) -> Now {
        Now { mono_ms, utc: None }
    }

    #[test]
    fn runs_down_and_reports_the_end_once() {
        let mut t = Timer {
            duration_s: 60,
            state: State::Idle,
        };
        assert_eq!(t.remaining_ms(&at(0)), 60_000);
        assert_eq!(t.percent(&at(0)), 0);
        assert_eq!(t.start(&at(1_000)), 60);
        assert_eq!(t.remaining_ms(&at(16_000)), 45_000);
        assert_eq!(t.percent(&at(16_000)), 25);
        assert!(!t.tick(&at(60_999)));
        assert!(t.tick(&at(61_000)));
        assert!(!t.tick(&at(61_100)));
        assert_eq!(t.state, State::Done);
        assert_eq!((t.remaining_ms(&at(70_000)), t.percent(&at(70_000))), (0, 100));
        assert_eq!(t.start(&at(80_000)), 60); // start again from the full duration
    }

    #[test]
    fn pause_and_continue() {
        let mut t = Timer {
            duration_s: 10,
            state: State::Idle,
        };
        t.start(&at(0));
        t.pause(&at(3_500));
        assert_eq!(t.state, State::Paused { left_ms: 6_500 });
        assert_eq!(t.remaining_ms(&at(99_000)), 6_500);
        assert!(!t.set_duration(20)); // not while paused
        assert_eq!(t.start(&at(100_000)), 7); // 6.5 s, rounded up
        assert_eq!(t.remaining_ms(&at(101_000)), 5_500);
        t.reset();
        assert_eq!(t.state, State::Idle);
        assert!(t.set_duration(20));
        assert!(!t.set_duration(0));
        assert!(!t.set_duration(MAX_SECONDS + 1));
    }

    #[test]
    fn duration_fields() {
        assert_eq!(parse_duration("", "5", ""), Some(300));
        assert_eq!(parse_duration("1", "30", "15"), Some(5415));
        assert_eq!(parse_duration("99", "59", "59"), Some(MAX_SECONDS));
        assert_eq!(parse_duration(" 0", "0", "1 "), Some(1));
        assert_eq!(parse_duration("", "", ""), None);
        assert_eq!(parse_duration("0", "60", "0"), None);
        assert_eq!(parse_duration("100", "0", "0"), None);
        assert_eq!(parse_duration("", "x", ""), None);
        assert_eq!(parse_duration("", "-1", ""), None);
    }

    #[test]
    fn restore_pauses_a_timer_from_an_unknown_boot() {
        let mut t = Timer {
            duration_s: 60,
            state: State::Running {
                mark: Mark::saved(1_000, 0),
                left_ms: 42_000,
            },
        };
        t.restore(&at(10));
        assert_eq!(t.state, State::Paused { left_ms: 42_000 });
    }
}
