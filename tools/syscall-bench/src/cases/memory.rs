//! Mappings, page faults and protection changes. A browser reserves gigabytes, commits parts of them, and its
//! JavaScript engine switches code pages between writable and executable.

use crate::measure::{self, elapsed, now, Config, Report};
use crate::sys::{self, call, nr, Fd, Map, Result, PAGE};
use std::sync::atomic::{AtomicBool, Ordering};

const RW: u64 = sys::PROT_READ | sys::PROT_WRITE;
const RX: u64 = sys::PROT_READ | sys::PROT_EXEC;
const K64: usize = 64 << 10;
const M256: usize = 256 << 20;

/// Per page: the first touch of anonymous memory.
pub fn page_fault(config: &Config) -> Result<Report> {
    const PAGES: usize = 1024;
    measure::timed(config, PAGES as u64, || {
        let map = Map::anonymous(PAGES * PAGE, RW)?;
        let start = now();
        map.touch(map.len);
        Ok(elapsed(start))
    })
}

pub fn map_unmap(config: &Config) -> Result<Report> {
    measure::each(config, 100, || Map::anonymous(K64, RW).map(drop))
}

pub fn map_touch_unmap(config: &Config) -> Result<Report> {
    measure::each(config, 10, || {
        Map::anonymous(K64, RW)?.touch(K64);
        Ok(())
    })
}

/// The same as `map_unmap` when the process has 1000 mappings already.
pub fn map_unmap_crowded(config: &Config) -> Result<Report> {
    // neighbours with different rights are not joined into one
    let crowd = (0..1000)
        .map(|i| Map::anonymous(PAGE, if i % 2 == 0 { RW } else { sys::PROT_READ }))
        .collect::<Result<Vec<_>>>()?;
    let report = map_unmap(config);
    drop(crowd);
    report
}

fn switch(config: &Config, len: usize, other: u64) -> Result<Report> {
    let map = Map::anonymous(len, RW)?;
    map.touch(len);
    // two calls a turn
    measure::timed(config, 200, || {
        let start = now();
        for _ in 0..100 {
            map.protect(0, len, other)?;
            map.protect(0, len, RW)?;
        }
        Ok(elapsed(start))
    })
}

pub fn protect_read_only(config: &Config) -> Result<Report> {
    switch(config, PAGE, sys::PROT_READ)
}

pub fn protect_exec(config: &Config) -> Result<Report> {
    switch(config, K64, RX)
}

/// The same while a second thread keeps another core busy in the same address space.
pub fn protect_exec_threads(config: &Config) -> Result<Report> {
    let stop = AtomicBool::new(false);
    std::thread::scope(|scope| {
        super::sync::spawn(scope, || {
            while !stop.load(Ordering::Relaxed) {
                std::hint::spin_loop();
            }
        })?;
        let report = switch(config, K64, RX);
        stop.store(true, Ordering::Relaxed);
        report
    })
}

fn reserve_of(len: usize) -> Result<Map> {
    Map::new(len, sys::PROT_NONE, sys::MAP_PRIVATE | sys::MAP_ANONYMOUS | sys::MAP_NORESERVE, u64::MAX)
}

/// Reserve and give back: should cost the same for any size.
pub fn reserve_1g(config: &Config) -> Result<Report> {
    measure::each(config, 1, || reserve_of(1 << 30).map(drop))
}

pub fn reserve_16g(config: &Config) -> Result<Report> {
    measure::each(config, 1, || reserve_of(16 << 30).map(drop))
}

/// Make 64 KB in the middle of a reservation usable, touch it, take it back (mprotect).
pub fn reserve_commit(config: &Config) -> Result<Report> {
    let map = reserve_of(M256)?;
    let at = M256 / 2;
    measure::each(config, 10, || {
        map.protect(at, K64, RW)?;
        // SAFETY: just made writable, inside the mapping.
        unsafe { std::ptr::write_volatile((map.at + at as u64) as *mut u8, 1) };
        map.protect(at, K64, sys::PROT_NONE).map(drop)
    })
}

/// The same with mmap(MAP_FIXED), the other way allocators do it.
pub fn reserve_fixed(config: &Config) -> Result<Report> {
    let map = reserve_of(M256)?;
    let at = map.at + (M256 / 2) as u64;
    let flags = sys::MAP_PRIVATE | sys::MAP_ANONYMOUS | sys::MAP_FIXED;
    measure::each(config, 10, || {
        // SAFETY: inside the reservation owned above, to which no reference exists.
        unsafe { call(nr::MMAP, [at, K64 as u64, RW, flags, u64::MAX, 0]) }.map(drop)
    })
}

/// A protection change over a large range that has no pages: the cost of walking it.
pub fn protect_untouched(config: &Config) -> Result<Report> {
    let map = reserve_of(M256)?;
    measure::timed(config, 2, || {
        let start = now();
        map.protect(0, M256, RW)?;
        map.protect(0, M256, sys::PROT_NONE)?;
        Ok(elapsed(start))
    })
}

pub fn map_file(config: &Config) -> Result<Report> {
    let file = super::files::Scratch::new(config, K64)?;
    measure::each(config, 10, || {
        Map::new(K64, sys::PROT_READ, sys::MAP_PRIVATE, file.fd.0).map(drop)
    })
}

/// Create shared memory of 1 MB, map it, touch every page, drop it: how a frame buffer travels.
pub fn memfd(config: &Config) -> Result<Report> {
    const LEN: usize = 1 << 20;
    measure::each(config, 1, || {
        // SAFETY: the name is a terminated string.
        let fd = Fd(unsafe { call(nr::MEMFD_CREATE, [c"bench".as_ptr() as u64, 0]) }?);
        // SAFETY: no pointers.
        unsafe { call(nr::FTRUNCATE, [fd.0, LEN as u64]) }?;
        Map::new(LEN, RW, sys::MAP_SHARED, fd.0)?.touch(LEN);
        Ok(())
    })
}
