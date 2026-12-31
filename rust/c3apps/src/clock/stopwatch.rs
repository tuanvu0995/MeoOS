//! Stopwatch state and lap statistics.

use super::mark::{Mark, Now};
use alloc::vec::Vec;

pub const MAX_LAPS: usize = 99;

#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Stopwatch {
    /// Time gathered in earlier runs, before `mark`.
    pub base_ms: u64,
    /// Set while it runs.
    pub mark: Option<Mark>,
    /// The total at the moment of each lap, oldest first.
    pub laps: Vec<u64>,
}

/// One row of the lap table.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Lap {
    /// 1 = the first lap
    pub number: usize,
    pub time_ms: u64,
    pub total_ms: u64,
    pub fastest: bool,
    pub slowest: bool,
}

impl Stopwatch {
    pub fn running(&self) -> bool {
        self.mark.is_some()
    }

    pub fn total_ms(&self, now: &Now) -> u64 {
        self.base_ms + self.mark.and_then(|m| m.elapsed_ms(now)).unwrap_or(0)
    }

    pub fn start(&mut self, now: &Now) {
        if self.mark.is_none() {
            self.mark = Some(Mark::new(now));
        }
    }

    pub fn stop(&mut self, now: &Now) {
        self.base_ms = self.total_ms(now);
        self.mark = None;
    }

    pub fn reset(&mut self) {
        *self = Stopwatch::default();
    }

    /// Record a lap. False when it is not running or the table is full.
    pub fn lap(&mut self, now: &Now) -> bool {
        if !self.running() || self.laps.len() >= MAX_LAPS {
            return false;
        }
        self.laps.push(self.total_ms(now));
        true
    }

    /// After loading: a mark that cannot be placed any more (another boot, no clock) stops the stopwatch
    /// at what it had gathered before.
    pub fn restore(&mut self, now: &Now) {
        if self.mark.is_some_and(|m| m.elapsed_ms(now).is_none()) {
            self.mark = None;
        }
    }

    /// The lap table, newest first. Fastest and slowest are marked once there are two laps; of equal laps
    /// the earlier one is marked.
    pub fn lap_rows(&self) -> Vec<Lap> {
        let times: Vec<u64> = (0..self.laps.len())
            .map(|i| self.laps[i] - if i > 0 { self.laps[i - 1] } else { 0 })
            .collect();
        let pick = |best: fn(u64, u64) -> bool| {
            (times.len() >= 2).then(|| (1..times.len()).fold(0, |b, i| if best(times[i], times[b]) { i } else { b }))
        };
        let (fastest, slowest) = (pick(|a, b| a < b), pick(|a, b| a > b));
        (0..times.len())
            .rev()
            .map(|i| Lap {
                number: i + 1,
                time_ms: times[i],
                total_ms: self.laps[i],
                fastest: fastest == Some(i),
                slowest: slowest == Some(i) && fastest != slowest,
            })
            .collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn at(mono_ms: u32) -> Now {
        Now { mono_ms, utc: None }
    }

    #[test]
    fn start_stop_start() {
        let mut s = Stopwatch::default();
        assert_eq!(s.total_ms(&at(500)), 0);
        s.start(&at(1_000));
        s.start(&at(1_500)); // a second start changes nothing
        assert_eq!(s.total_ms(&at(3_000)), 2_000);
        s.stop(&at(4_000));
        assert!(!s.running());
        assert_eq!(s.total_ms(&at(9_000)), 3_000);
        s.start(&at(10_000));
        assert_eq!(s.total_ms(&at(10_250)), 3_250);
        s.reset();
        assert_eq!(s, Stopwatch::default());
    }

    #[test]
    fn laps_and_marks() {
        let mut s = Stopwatch::default();
        assert!(!s.lap(&at(0))); // not running
        s.start(&at(0));
        for t in [3_000, 5_000, 9_000, 11_000] {
            assert!(s.lap(&at(t)));
        }
        let rows = s.lap_rows();
        assert_eq!(
            rows.iter()
                .map(|l| (l.number, l.time_ms, l.total_ms))
                .collect::<Vec<_>>(),
            [
                (4, 2_000, 11_000),
                (3, 4_000, 9_000),
                (2, 2_000, 5_000),
                (1, 3_000, 3_000)
            ]
        );
        assert_eq!(
            rows.iter().filter(|l| l.fastest).map(|l| l.number).collect::<Vec<_>>(),
            [2]
        );
        assert_eq!(
            rows.iter().filter(|l| l.slowest).map(|l| l.number).collect::<Vec<_>>(),
            [3]
        );
    }

    #[test]
    fn one_lap_or_equal_laps_carry_no_slowest() {
        let mut s = Stopwatch::default();
        s.start(&at(0));
        s.lap(&at(1_000));
        assert!(s.lap_rows().iter().all(|l| !l.fastest && !l.slowest));
        s.lap(&at(2_000));
        let rows = s.lap_rows();
        assert_eq!(rows.iter().filter(|l| l.fastest).count(), 1);
        assert_eq!(rows.iter().filter(|l| l.slowest).count(), 0);
    }

    #[test]
    fn lap_table_is_bounded() {
        let mut s = Stopwatch::default();
        s.start(&at(0));
        for i in 0..MAX_LAPS as u32 {
            assert!(s.lap(&at(i * 10 + 10)));
        }
        assert!(!s.lap(&at(5_000)));
        assert_eq!(s.laps.len(), MAX_LAPS);
    }

    #[test]
    fn restore_drops_a_mark_from_an_unknown_boot() {
        let mut s = Stopwatch {
            base_ms: 4_000,
            mark: Some(Mark::saved(1_000, 0)),
            laps: Vec::new(),
        };
        s.restore(&at(50));
        assert!(!s.running());
        assert_eq!(s.total_ms(&at(60)), 4_000);
        let boot = 1_798_000_000;
        let mut s = Stopwatch {
            base_ms: 4_000,
            mark: Some(Mark::saved(1_000, boot)),
            laps: Vec::new(),
        };
        let now = Now {
            mono_ms: 3_000,
            utc: Some(boot + 3),
        };
        s.restore(&now);
        assert!(s.running());
        assert_eq!(s.total_ms(&now), 6_000);
    }
}
