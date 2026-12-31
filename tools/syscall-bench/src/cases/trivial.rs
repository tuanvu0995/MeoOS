//! The cost of entering the kernel at all, and timers.

use crate::measure::{self, Config, Report};
use crate::sys::{call, nr, Result};

pub fn getpid(config: &Config) -> Result<Report> {
    // SAFETY: no pointers.
    measure::each(config, 1000, || unsafe { call(nr::GETPID, []) }.map(drop))
}

pub fn clock_gettime(config: &Config) -> Result<Report> {
    let mut ts = [0u64; 2];
    // SAFETY: the call writes a struct timespec. Made as a system call on purpose, without a vDSO.
    measure::each(config, 1000, || unsafe { call(nr::CLOCK_GETTIME, [1, ts.as_mut_ptr() as u64]) }.map(drop))
}

pub fn sched_yield(config: &Config) -> Result<Report> {
    // SAFETY: no pointers.
    measure::each(config, 1000, || unsafe { call(nr::SCHED_YIELD, []) }.map(drop))
}

/// How long a sleep of 100 us really takes: the granularity of timeouts.
pub fn nanosleep_100us(config: &Config) -> Result<Report> {
    let ts = [0u64, 100_000];
    // SAFETY: the call reads a struct timespec.
    measure::each(config, 1, || unsafe { call(nr::NANOSLEEP, [ts.as_ptr() as u64, 0]) }.map(drop))
}
