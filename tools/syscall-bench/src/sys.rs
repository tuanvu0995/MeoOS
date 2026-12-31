//! System calls of Linux on arm64, made directly: what is measured is the call, not a C library around it.

use std::arch::asm;

/// The error of a failed call, as a positive number.
pub type Errno = i32;
pub type Result<T = u64> = std::result::Result<T, Errno>;

pub const EAGAIN: Errno = 11;

pub mod nr {
    pub const EVENTFD2: u64 = 19;
    pub const EPOLL_CREATE1: u64 = 20;
    pub const EPOLL_CTL: u64 = 21;
    pub const EPOLL_PWAIT: u64 = 22;
    pub const UNLINKAT: u64 = 35;
    pub const FTRUNCATE: u64 = 46;
    pub const OPENAT: u64 = 56;
    pub const CLOSE: u64 = 57;
    pub const PIPE2: u64 = 59;
    pub const READ: u64 = 63;
    pub const WRITE: u64 = 64;
    pub const PREAD64: u64 = 67;
    pub const PWRITE64: u64 = 68;
    pub const PPOLL: u64 = 73;
    pub const NEWFSTATAT: u64 = 79;
    pub const FSTAT: u64 = 80;
    pub const FSYNC: u64 = 82;
    pub const EXIT_GROUP: u64 = 94;
    pub const FUTEX: u64 = 98;
    pub const NANOSLEEP: u64 = 101;
    pub const CLOCK_GETTIME: u64 = 113;
    pub const CLOCK_GETRES: u64 = 114;
    pub const SCHED_YIELD: u64 = 124;
    pub const GETPID: u64 = 172;
    pub const SOCKETPAIR: u64 = 199;
    pub const SENDMSG: u64 = 211;
    pub const RECVMSG: u64 = 212;
    pub const MUNMAP: u64 = 215;
    pub const CLONE: u64 = 220;
    pub const EXECVE: u64 = 221;
    pub const MMAP: u64 = 222;
    pub const MPROTECT: u64 = 226;
    pub const WAIT4: u64 = 260;
    pub const MEMFD_CREATE: u64 = 279;
}

/// # Safety
/// The arguments must be what the call `number` expects: pointers must be valid for what the kernel does with them.
pub unsafe fn raw(number: u64, a: [u64; 6]) -> i64 {
    let result: i64;
    unsafe {
        asm!("svc #0", in("x8") number, inlateout("x0") a[0] => result, in("x1") a[1], in("x2") a[2],
             in("x3") a[3], in("x4") a[4], in("x5") a[5], options(nostack));
    }
    result
}

/// `raw` with the negative errno turned into an error. Missing trailing arguments are 0.
///
/// # Safety
/// As for `raw`.
pub unsafe fn call<const N: usize>(number: u64, args: [u64; N]) -> Result {
    let mut a = [0u64; 6];
    a[..N].copy_from_slice(&args);
    let r = unsafe { raw(number, a) };
    if (-4095..0).contains(&r) { Err(-r as Errno) } else { Ok(r as u64) }
}

/// A descriptor that is closed when it goes out of scope.
pub struct Fd(pub u64);

impl Drop for Fd {
    fn drop(&mut self) {
        // SAFETY: closing a number has no memory effects.
        let _ = unsafe { call(nr::CLOSE, [self.0]) };
    }
}

pub fn read(fd: u64, buf: &mut [u8]) -> Result<usize> {
    // SAFETY: the kernel writes at most buf.len() bytes into buf.
    unsafe { call(nr::READ, [fd, buf.as_mut_ptr() as u64, buf.len() as u64]) }.map(|n| n as usize)
}

pub fn write(fd: u64, buf: &[u8]) -> Result<usize> {
    // SAFETY: the kernel only reads buf.
    unsafe { call(nr::WRITE, [fd, buf.as_ptr() as u64, buf.len() as u64]) }.map(|n| n as usize)
}

/// Both ends of a pipe or a socket pair: (first, second).
fn pair<const N: usize>(number: u64, mut args: [u64; N], at: usize) -> Result<(Fd, Fd)> {
    let mut fds = [0i32; 2];
    args[at] = fds.as_mut_ptr() as u64;
    // SAFETY: the call writes two descriptors into fds.
    unsafe { call(number, args) }?;
    Ok((Fd(fds[0] as u64), Fd(fds[1] as u64)))
}

/// (read end, write end)
pub fn pipe() -> Result<(Fd, Fd)> {
    pair(nr::PIPE2, [0, 0], 0)
}

pub const SOCK_STREAM: u64 = 1;
pub const SOCK_SEQPACKET: u64 = 5;

pub fn socketpair(kind: u64) -> Result<(Fd, Fd)> {
    pair(nr::SOCKETPAIR, [1 /* AF_UNIX */, kind, 0, 0], 3)
}

pub fn eventfd() -> Result<Fd> {
    // SAFETY: no pointers.
    unsafe { call(nr::EVENTFD2, [0, 0]) }.map(Fd)
}

pub const PROT_NONE: u64 = 0;
pub const PROT_READ: u64 = 1;
pub const PROT_WRITE: u64 = 2;
pub const PROT_EXEC: u64 = 4;
pub const MAP_SHARED: u64 = 0x01;
pub const MAP_PRIVATE: u64 = 0x02;
pub const MAP_FIXED: u64 = 0x10;
pub const MAP_ANONYMOUS: u64 = 0x20;
pub const MAP_NORESERVE: u64 = 0x4000;
pub const PAGE: usize = 4096;

/// A mapping that is removed when it goes out of scope.
pub struct Map {
    pub at: u64,
    pub len: usize,
}

impl Map {
    pub fn new(len: usize, prot: u64, flags: u64, fd: u64) -> Result<Map> {
        // SAFETY: the kernel chooses the address, so no memory in use is touched.
        let at = unsafe { call(nr::MMAP, [0, len as u64, prot, flags, fd, 0]) }?;
        Ok(Map { at, len })
    }

    pub fn anonymous(len: usize, prot: u64) -> Result<Map> {
        Map::new(len, prot, MAP_PRIVATE | MAP_ANONYMOUS, u64::MAX)
    }

    pub fn protect(&self, offset: usize, len: usize, prot: u64) -> Result {
        assert!(offset + len <= self.len);
        // SAFETY: inside this mapping, to which no Rust reference exists.
        unsafe { call(nr::MPROTECT, [self.at + offset as u64, len as u64, prot]) }
    }

    /// Writes one byte to every page of the first `len` bytes, which must be writable.
    pub fn touch(&self, len: usize) {
        assert!(len <= self.len);
        for offset in (0..len).step_by(PAGE) {
            // SAFETY: inside this mapping and writable.
            unsafe { std::ptr::write_volatile((self.at + offset as u64) as *mut u8, 1) };
        }
    }
}

impl Drop for Map {
    fn drop(&mut self) {
        // SAFETY: the mapping is owned by this value.
        let _ = unsafe { call(nr::MUNMAP, [self.at, self.len as u64]) };
    }
}

const FUTEX_WAIT_PRIVATE: u64 = 128;
const FUTEX_WAKE_PRIVATE: u64 = 129;

/// Sleeps while `*word == value`.
pub fn futex_wait(word: &std::sync::atomic::AtomicU32, value: u32) -> Result {
    // SAFETY: the word lives as long as the call; no timeout.
    unsafe { call(nr::FUTEX, [word.as_ptr() as u64, FUTEX_WAIT_PRIVATE, value as u64, 0]) }
}

pub fn futex_wake(word: &std::sync::atomic::AtomicU32, count: u32) -> Result {
    // SAFETY: the word lives as long as the call.
    unsafe { call(nr::FUTEX, [word.as_ptr() as u64, FUTEX_WAKE_PRIVATE, count as u64]) }
}
