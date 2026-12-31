//! Timing and reporting. Time is the virtual counter (CNTVCT_EL0), which both systems let a program read without
//! a system call. Its step under a hypervisor on Apple silicon is about 42 ns, so short operations are timed in
//! batches and the figure is the time of one.

use crate::sys::{self, Result};
use std::arch::asm;

#[derive(Default)]
pub struct Config {
    pub quick: bool,
    /// Folder for the files of the file cases, from --dir; empty: see `dir()`
    pub dir: String,
    /// Path of this program, for the process start case
    pub program: String,
}

impl Config {
    /// Where the file cases write. On MeoOS a program that is not part of the system may write only its own data
    /// folder, which C3_APPDATA names; elsewhere /tmp.
    pub fn dir(&self) -> String {
        if !self.dir.is_empty() {
            return self.dir.clone();
        }
        std::env::var("C3_APPDATA").unwrap_or_else(|_| "/tmp".to_string())
    }

    pub fn samples(&self) -> usize {
        if self.quick { 50 } else { 500 }
    }

    /// Longest time one case may take, in seconds; at least `MIN_SAMPLES` samples are taken anyway.
    fn budget(&self) -> u64 {
        if self.quick { 1 } else { 3 }
    }
}

const MIN_SAMPLES: usize = 20;

pub fn now() -> u64 {
    let ticks: u64;
    // SAFETY: reading the counter has no effect; the barrier keeps it from being read early.
    unsafe { asm!("isb", "mrs {0}, cntvct_el0", out(reg) ticks, options(nostack)) };
    ticks
}

fn frequency() -> u64 {
    let hz: u64;
    // SAFETY: a constant register.
    unsafe { asm!("mrs {0}, cntfrq_el0", out(reg) hz, options(nostack, nomem)) };
    hz
}

pub fn elapsed(since: u64) -> u64 {
    now() - since
}

pub struct Report {
    unit: &'static str,
    median: f64,
    p99: f64,
    best: f64,
    samples: usize,
    batch: u64,
}

impl Report {
    pub fn print(&self, name: &str) {
        println!("bench case={name} unit={} median={:.1} p99={:.1} best={:.1} samples={} batch={}",
                 self.unit, self.median, self.p99, self.best, self.samples, self.batch);
    }
}

fn percentile(sorted: &[f64], p: usize) -> f64 {
    sorted[(sorted.len() - 1) * p / 100]
}

/// `op` does `batch` operations and returns the counter ticks they took (it may do more around them).
/// A tenth of the samples is run first and thrown away.
fn collect(config: &Config, want: usize, batch: u64, mut op: impl FnMut() -> Result<u64>) -> Result<Vec<f64>> {
    let hz = frequency() as f64;
    let limit = config.budget() * frequency();
    let start = now();
    for _ in 0..want / 10 + 1 {
        op()?;
        if elapsed(start) > limit / 4 {
            break;
        }
    }
    let start = now();
    let mut ns = Vec::with_capacity(want);
    while ns.len() < want && (ns.len() < MIN_SAMPLES || elapsed(start) < limit) {
        ns.push(op()? as f64 * 1e9 / hz / batch as f64);
    }
    ns.sort_by(f64::total_cmp);
    Ok(ns)
}

/// Time per operation, where `op` times its own `batch` operations.
pub fn timed(config: &Config, batch: u64, op: impl FnMut() -> Result<u64>) -> Result<Report> {
    let ns = collect(config, config.samples(), batch, op)?;
    Ok(Report { unit: "ns", median: percentile(&ns, 50), p99: percentile(&ns, 99), best: ns[0],
                samples: ns.len(), batch })
}

/// Time per operation of `op`, run `batch` times per sample.
pub fn each(config: &Config, batch: u64, mut op: impl FnMut() -> Result<()>) -> Result<Report> {
    timed(config, batch, || {
        let start = now();
        for _ in 0..batch {
            op()?;
        }
        Ok(elapsed(start))
    })
}

/// As `each`, one run of `op` per sample and many samples: for wake-up times, whose tail matters.
pub fn latency(config: &Config, op: impl FnMut() -> Result<()>) -> Result<Report> {
    latency_of(config, 1, op)
}

/// `latency` of an `op` that does `per_run` equal things (two wake-ups of a round trip): the figures are for one.
pub fn latency_of(config: &Config, per_run: u64, mut op: impl FnMut() -> Result<()>) -> Result<Report> {
    let want = config.samples() * 10;
    let ns = collect(config, want, per_run, || {
        let start = now();
        op()?;
        Ok(elapsed(start))
    })?;
    Ok(Report { unit: "ns", median: percentile(&ns, 50), p99: percentile(&ns, 99), best: ns[0],
                samples: ns.len(), batch: per_run })
}

/// MB/s (1 MB = 10^6 bytes) of `op`, which moves `bytes`. The number of calls is fixed, so that a thread on the
/// other end knows how much to send: `rounds(config)`.
pub fn throughput(config: &Config, bytes: usize, mut op: impl FnMut() -> Result<()>) -> Result<Report> {
    let hz = frequency() as f64;
    let mut ns = Vec::new();
    for round in 0..rounds(config) {
        let start = now();
        op()?;
        if round >= WARMUP_ROUNDS {
            ns.push(elapsed(start) as f64 * 1e9 / hz);
        }
    }
    ns.sort_by(f64::total_cmp);
    let rate = |t: f64| bytes as f64 * 1000.0 / t;
    Ok(Report { unit: "MB/s", median: rate(percentile(&ns, 50)), p99: rate(percentile(&ns, 99)), best: rate(ns[0]),
                samples: ns.len(), batch: 1 })
}

const WARMUP_ROUNDS: usize = 3;

pub fn rounds(config: &Config) -> usize {
    WARMUP_ROUNDS + if config.quick { 10 } else { 50 }
}

/// What the figures depend on: cores, the counter, and the step of CLOCK_MONOTONIC.
pub fn header() {
    let cpus = std::thread::available_parallelism().map_or(0, |n| n.get());
    let mut ts = [0u64; 2];
    let time = |ts: &mut [u64; 2]| {
        // SAFETY: the call writes a struct timespec.
        let _ = unsafe { sys::call(sys::nr::CLOCK_GETTIME, [1, ts.as_mut_ptr() as u64]) };
        ts[0] * 1_000_000_000 + ts[1]
    };
    let mut step = u64::MAX;
    for _ in 0..200 {
        let (first, start) = (time(&mut ts), now());
        let mut next = first;
        while next == first && elapsed(start) < frequency() / 10 {
            next = time(&mut ts);
        }
        if next > first {
            step = step.min(next - first);
        }
    }
    let mut res = [0u64; 2];
    // SAFETY: the call writes a struct timespec.
    let _ = unsafe { sys::call(sys::nr::CLOCK_GETRES, [1, res.as_mut_ptr() as u64]) };
    println!("bench-info cpus={cpus} counter_hz={} clock_getres_ns={} clock_step_ns={step}", frequency(), res[1]);
}
