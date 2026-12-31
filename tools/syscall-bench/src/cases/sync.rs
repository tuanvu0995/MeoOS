//! Futexes and threads: what every lock and every thread pool rests on.

use crate::measure::{self, Config, Report};
use crate::sys::{self, futex_wait, futex_wake, Result, EAGAIN};
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::thread;

pub fn wake_none(config: &Config) -> Result<Report> {
    let word = AtomicU32::new(0);
    measure::each(config, 1000, || futex_wake(&word, 1).map(drop))
}

pub fn wait_changed(config: &Config) -> Result<Report> {
    let word = AtomicU32::new(1);
    measure::each(config, 1000, || match futex_wait(&word, 0) {
        Err(EAGAIN) => Ok(()),
        other => other.map(drop),
    })
}

/// A thread of its own, or the error that says there are none.
pub fn spawn<'scope>(scope: &'scope thread::Scope<'scope, '_>, run: impl FnOnce() + Send + 'scope) -> Result<()> {
    thread::Builder::new().stack_size(64 << 10).spawn_scoped(scope, run)
        .map(drop)
        .map_err(|e| e.raw_os_error().unwrap_or(sys::EAGAIN))
}

/// Two threads that hand a turn to each other: one operation is two wake-ups.
pub fn pingpong(config: &Config) -> Result<Report> {
    let (turn, stop) = (AtomicU32::new(0), AtomicBool::new(false));
    let wait_for = |value: u32| {
        while turn.load(Ordering::SeqCst) != value {
            let _ = futex_wait(&turn, 1 - value);
        }
    };
    let give = |value: u32| {
        turn.store(value, Ordering::SeqCst);
        futex_wake(&turn, 1).map(drop)
    };
    // fails here, not in a thread that the other then waits for
    futex_wake(&turn, 1)?;
    thread::scope(|scope| {
        spawn(scope, || loop {
            wait_for(1);
            if stop.load(Ordering::SeqCst) {
                break;
            }
            let _ = give(0);
        })?;
        let report = measure::latency(config, || {
            give(1)?;
            wait_for(0);
            Ok(())
        });
        stop.store(true, Ordering::SeqCst);
        give(1)?;
        report
    })
}

pub fn create_join(config: &Config) -> Result<Report> {
    measure::each(config, 1, || {
        let thread = thread::Builder::new().stack_size(64 << 10).spawn(|| {})
            .map_err(|e| e.raw_os_error().unwrap_or(sys::EAGAIN))?;
        let _ = thread.join();
        Ok(())
    })
}
