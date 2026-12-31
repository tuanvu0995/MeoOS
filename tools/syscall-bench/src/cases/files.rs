//! Files: opening, looking up, reading and writing.

use crate::measure::{self, Config, Report};
use crate::sys::{call, nr, Fd, Result};
use std::ffi::CString;

const AT_FDCWD: u64 = -100i64 as u64;
const RDWR_CREATE_TRUNCATE: u64 = 2 | 0o100 | 0o1000;
const BLOCK: usize = 4096;

/// A file of `len` bytes, removed when it goes out of scope.
pub struct Scratch {
    pub fd: Fd,
    path: CString,
}

impl Scratch {
    pub fn new(config: &Config, len: usize) -> Result<Scratch> {
        let path = CString::new(format!("{}/syscall-bench.data", config.dir())).map_err(|_| 22)?;
        // SAFETY: the path is a terminated string.
        let fd = Fd(unsafe { call(nr::OPENAT, [AT_FDCWD, path.as_ptr() as u64, RDWR_CREATE_TRUNCATE, 0o600]) }?);
        let file = Scratch { fd, path };
        let block = [7u8; BLOCK];
        for at in (0..len).step_by(BLOCK) {
            file.pwrite(&block, at)?;
        }
        Ok(file)
    }

    fn pread(&self, buf: &mut [u8], at: usize) -> Result {
        // SAFETY: the kernel writes at most buf.len() bytes into buf.
        unsafe { call(nr::PREAD64, [self.fd.0, buf.as_mut_ptr() as u64, buf.len() as u64, at as u64]) }
    }

    fn pwrite(&self, buf: &[u8], at: usize) -> Result {
        // SAFETY: the kernel only reads buf.
        unsafe { call(nr::PWRITE64, [self.fd.0, buf.as_ptr() as u64, buf.len() as u64, at as u64]) }
    }
}

impl Drop for Scratch {
    fn drop(&mut self) {
        // SAFETY: the path is a terminated string.
        let _ = unsafe { call(nr::UNLINKAT, [AT_FDCWD, self.path.as_ptr() as u64, 0]) };
    }
}

pub fn open_close(config: &Config) -> Result<Report> {
    let file = Scratch::new(config, BLOCK)?;
    measure::each(config, 10, || {
        // SAFETY: the path is a terminated string.
        unsafe { call(nr::OPENAT, [AT_FDCWD, file.path.as_ptr() as u64, 0, 0]) }.map(|fd| drop(Fd(fd)))
    })
}

pub fn stat(config: &Config) -> Result<Report> {
    let file = Scratch::new(config, BLOCK)?;
    let mut out = [0u64; 16];
    measure::each(config, 10, || {
        // SAFETY: struct stat is 128 bytes, as `out`.
        unsafe { call(nr::NEWFSTATAT, [AT_FDCWD, file.path.as_ptr() as u64, out.as_mut_ptr() as u64, 0]) }.map(drop)
    })
}

pub fn fstat(config: &Config) -> Result<Report> {
    let file = Scratch::new(config, BLOCK)?;
    let mut out = [0u64; 16];
    measure::each(config, 100, || {
        // SAFETY: struct stat is 128 bytes, as `out`.
        unsafe { call(nr::FSTAT, [file.fd.0, out.as_mut_ptr() as u64]) }.map(drop)
    })
}

/// The same block again and again: served from memory where there is a cache.
pub fn pread(config: &Config) -> Result<Report> {
    let file = Scratch::new(config, BLOCK)?;
    let mut buf = [0u8; BLOCK];
    measure::each(config, 100, || file.pread(&mut buf, 0).map(drop))
}

pub fn pwrite(config: &Config) -> Result<Report> {
    let file = Scratch::new(config, BLOCK)?;
    let buf = [9u8; BLOCK];
    measure::each(config, 10, || file.pwrite(&buf, 0).map(drop))
}

pub fn write_fsync(config: &Config) -> Result<Report> {
    let file = Scratch::new(config, BLOCK)?;
    let buf = [9u8; BLOCK];
    measure::each(config, 1, || {
        file.pwrite(&buf, 0)?;
        // SAFETY: no pointers.
        unsafe { call(nr::FSYNC, [file.fd.0]) }.map(drop)
    })
}

/// A 4 MB file read from start to end in blocks of 64 KB.
pub fn read_stream(config: &Config) -> Result<Report> {
    const LEN: usize = 4 << 20;
    let file = Scratch::new(config, LEN)?;
    let mut buf = vec![0u8; 64 << 10];
    measure::throughput(config, LEN, || {
        (0..LEN).step_by(buf.len()).try_for_each(|at| file.pread(&mut buf, at).map(drop))
    })
}
