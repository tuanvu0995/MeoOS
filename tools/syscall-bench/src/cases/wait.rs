//! eventfd, ppoll and epoll: how event loops sleep and are woken; also with many other threads in the process.

use super::sync::spawn;
use crate::measure::{self, Config, Report};
use crate::sys::{self, call, futex_wait, futex_wake, nr, read, write, Fd, Result};
use std::sync::atomic::{AtomicU32, Ordering};
use std::thread;
use std::time::Duration;

const POLLIN: i16 = 1;
const ONE: [u8; 8] = 1u64.to_ne_bytes();

#[repr(C)]
#[derive(Clone, Copy)]
#[allow(dead_code)] // read by the kernel
struct PollFd {
    fd: i32,
    events: i16,
    revents: i16,
}

/// struct epoll_event of arm64
#[repr(C)]
#[derive(Clone, Copy)]
#[allow(dead_code)] // read by the kernel
struct Event {
    events: u32,
    data: u64,
}

fn post(fd: &Fd) -> Result<()> {
    write(fd.0, &ONE).map(drop)
}

fn take(fd: &Fd) -> Result<()> {
    read(fd.0, &mut [0u8; 8]).map(drop)
}

pub fn eventfd(config: &Config) -> Result<Report> {
    let fd = sys::eventfd()?;
    measure::each(config, 100, || {
        post(&fd)?;
        take(&fd)
    })
}

fn epoll_of(fds: &[Fd]) -> Result<Fd> {
    // SAFETY: no pointers.
    let ep = Fd(unsafe { call(nr::EPOLL_CREATE1, [0]) }?);
    for fd in fds {
        let event = Event { events: POLLIN as u32, data: fd.0 };
        // SAFETY: the call reads the event.
        unsafe { call(nr::EPOLL_CTL, [ep.0, 1 /* ADD */, fd.0, &event as *const Event as u64]) }?;
    }
    Ok(ep)
}

fn epoll_wait(ep: &Fd) -> Result<()> {
    let mut events = [Event { events: 0, data: 0 }; 32];
    // SAFETY: room for as many events as are asked for; no time limit, no signal mask.
    unsafe { call(nr::EPOLL_PWAIT, [ep.0, events.as_mut_ptr() as u64, 32, u64::MAX, 0, 8]) }.map(drop)
}

/// How a thread sleeps until an eventfd is signalled. The signal is taken (read) after every wait.
#[derive(Clone, Copy)]
pub enum Wait {
    /// in read() of the eventfd itself
    Read,
    Ppoll,
    Epoll,
}

/// One direction of a wake-up: an eventfd, and the epoll instance that watches it.
struct Signal {
    fd: Fd,
    epoll: Fd,
}

impl Signal {
    fn new() -> Result<Signal> {
        let fd = sys::eventfd()?;
        let epoll = epoll_of(std::slice::from_ref(&fd))?;
        Ok(Signal { fd, epoll })
    }

    fn wait(&self, how: Wait) -> Result<()> {
        match how {
            Wait::Read => {}
            Wait::Ppoll => ppoll_wait(&mut [PollFd { fd: self.fd.0 as i32, events: POLLIN, revents: 0 }])?,
            Wait::Epoll => epoll_wait(&self.epoll)?,
        }
        take(&self.fd)
    }
}

fn ppoll_wait(set: &mut [PollFd]) -> Result<()> {
    // SAFETY: the kernel reads and writes `set`; no time limit, no signal mask.
    unsafe { call(nr::PPOLL, [set.as_mut_ptr() as u64, set.len() as u64, 0, 0, 8]) }.map(drop)
}

/// Two threads that wake each other: the time of one wake-up, from the signal of one to the other running.
fn wake(config: &Config, how: Wait) -> Result<Report> {
    let (there, back) = (Signal::new()?, Signal::new()?);
    let stop = AtomicU32::new(0);
    thread::scope(|scope| {
        spawn(scope, || {
            while there.wait(how).is_ok() && stop.load(Ordering::SeqCst) == 0 && post(&back.fd).is_ok() {}
        })?;
        let report = measure::latency_of(config, 2, || {
            post(&there.fd)?;
            back.wait(how)
        });
        stop.store(1, Ordering::SeqCst);
        post(&there.fd)?;
        report
    })
}

/// `wake` while `others` more threads of the process sleep.
pub fn wake_among(config: &Config, how: Wait, others: usize, sleep: Sleep) -> Result<Report> {
    crowded(others, sleep, || wake(config, how))
}

/// `n` descriptors of which the last is ready.
fn ready_set(n: usize) -> Result<Vec<Fd>> {
    let fds = (0..n).map(|_| sys::eventfd()).collect::<Result<Vec<_>>>()?;
    post(&fds[n - 1])?;
    Ok(fds)
}

fn ppoll(config: &Config, n: usize) -> Result<Report> {
    let fds = ready_set(n)?;
    let mut set: Vec<PollFd> = fds.iter().map(|f| PollFd { fd: f.0 as i32, events: POLLIN, revents: 0 }).collect();
    measure::each(config, 100, || ppoll_wait(&mut set))
}

pub fn ppoll_1(config: &Config) -> Result<Report> {
    ppoll(config, 1)
}

pub fn ppoll_24(config: &Config) -> Result<Report> {
    ppoll(config, 24)
}

fn epoll(config: &Config, n: usize) -> Result<Report> {
    let fds = ready_set(n)?;
    let ep = epoll_of(&fds)?;
    measure::each(config, 100, || epoll_wait(&ep))
}

pub fn epoll_1(config: &Config) -> Result<Report> {
    epoll(config, 1)
}

pub fn epoll_24(config: &Config) -> Result<Report> {
    epoll(config, 24)
}

/// Where the other threads of a crowded process sleep.
#[derive(Clone, Copy)]
pub enum Sleep {
    Futex,
    /// in ppoll(), all on one eventfd that nothing signals until the end: other waiters of the same kind
    Ppoll,
}

/// Tries again for a second while there is no room for a thread: MeoOS counts an ended thread against the limit of
/// its process until a kernel task has collected it, which can be after the join returned.
fn retry(mut start: impl FnMut() -> Result<()>) -> Result<()> {
    for _ in 0..100 {
        match start() {
            Err(sys::EAGAIN) => thread::sleep(Duration::from_millis(10)),
            other => return other,
        }
    }
    start()
}

/// `run` while `others` more threads of the process sleep: what a wake-up must not slow down with. Unsupported
/// if the system does not give that many threads.
fn crowded(others: usize, sleep: Sleep, run: impl FnOnce() -> Result<Report>) -> Result<Report> {
    let gate = AtomicU32::new(0);
    let park = sys::eventfd()?;
    thread::scope(|scope| {
        let started = (0..others).try_for_each(|_| {
            retry(|| spawn(scope, || match sleep {
                Sleep::Futex => {
                    while gate.load(Ordering::SeqCst) == 0 {
                        let _ = futex_wait(&gate, 0);
                    }
                }
                Sleep::Ppoll => {
                    // not read: it stays ready and wakes all of them
                    let _ = ppoll_wait(&mut [PollFd { fd: park.0 as i32, events: POLLIN, revents: 0 }]);
                }
            }))
        });
        let report = started.and_then(|()| {
            thread::sleep(Duration::from_millis(100)); // let them fall asleep
            run()
        });
        gate.store(1, Ordering::SeqCst);
        futex_wake(&gate, u32::MAX >> 1)?;
        post(&park)?;
        report
    })
}

pub fn getpid_crowded(config: &Config) -> Result<Report> {
    crowded(256, Sleep::Futex, || super::trivial::getpid(config))
}

pub fn eventfd_crowded(config: &Config) -> Result<Report> {
    crowded(256, Sleep::Futex, || eventfd(config))
}

pub fn ppoll_crowded(config: &Config) -> Result<Report> {
    crowded(256, Sleep::Futex, || ppoll(config, 1))
}
