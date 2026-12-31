//! The calls of the system that the codec add-on needs and the app library has no function for: memory files, their
//! seals, mappings and pipes that no program was started for. The only `unsafe` code of the add-on's two ends.

use meokit::fs::File;

#[cfg(target_arch = "x86_64")]
mod number {
    pub const WRITE: u64 = 1;
    pub const MEMFD_CREATE: u64 = 319;
    pub const FTRUNCATE: u64 = 77;
    pub const FCNTL: u64 = 72;
    pub const MMAP: u64 = 9;
    pub const PIPE2: u64 = 293;
    pub const DUP: u64 = 32;
}

#[cfg(target_arch = "aarch64")]
mod number {
    pub const WRITE: u64 = 64;
    pub const MEMFD_CREATE: u64 = 279;
    pub const FTRUNCATE: u64 = 46;
    pub const FCNTL: u64 = 25;
    pub const MMAP: u64 = 222;
    pub const PIPE2: u64 = 59;
    pub const DUP: u64 = 23;
}

/// A call by its number; a negative result is an error.
///
/// # Safety
/// The arguments must be what the call takes: any address among them is read or written by the kernel.
pub unsafe fn call(number: u64, a: [u64; 6]) -> i64 {
    let result: i64;
    #[cfg(target_arch = "aarch64")]
    core::arch::asm!("svc #0", in("x8") number, inlateout("x0") a[0] => result, in("x1") a[1], in("x2") a[2],
                     in("x3") a[3], in("x4") a[4], in("x5") a[5], options(nostack));
    #[cfg(target_arch = "x86_64")]
    core::arch::asm!("syscall", inlateout("rax") number => result, in("rdi") a[0], in("rsi") a[1], in("rdx") a[2],
                     in("r10") a[3], in("r8") a[4], in("r9") a[5], lateout("rcx") _, lateout("r11") _,
                     options(nostack));
    result
}

/// A descriptor with its number, which the app library keeps to itself. Closed when dropped.
pub struct Fd {
    pub file: File,
    number: i32,
}

impl Fd {
    /// Descriptor `number`: one that was handed in or that a call here made. Take each once.
    pub fn new(number: i32) -> Fd {
        Fd { file: File::inherited(number), number }
    }

    pub fn number(&self) -> i32 {
        self.number
    }

    /// What was taken of `data`; `None` for an error.
    pub fn write(&self, data: &[u8]) -> Option<usize> {
        // SAFETY: the bytes and their number
        let n = unsafe { call(number::WRITE, [self.number as u64, data.as_ptr() as u64, data.len() as u64, 0, 0, 0]) };
        usize::try_from(n).ok()
    }

    pub fn set_nonblocking(&self) -> bool {
        // SAFETY: numbers only
        unsafe { call(number::FCNTL, [self.number as u64, F_SETFL, O_NONBLOCK, 0, 0, 0]) == 0 }
    }
}

const MFD_CLOEXEC: u64 = 1;
const MFD_ALLOW_SEALING: u64 = 2;
const F_SETFL: u64 = 4;
const O_NONBLOCK: u64 = 0o4000;
const F_ADD_SEALS: u64 = 1033;
const F_GET_SEALS: u64 = 1034;
const SEAL_SEAL: u64 = 1;
const SEAL_SHRINK: u64 = 2;
const SEAL_GROW: u64 = 4;

/// A memory file of `len` bytes that can never be made shorter or longer. Its pages are used once written.
pub fn memory(len: usize) -> Option<Fd> {
    let name = b"video\0";
    // SAFETY: a string that ends in a zero, and numbers
    let fd = unsafe {
        call(number::MEMFD_CREATE, [name.as_ptr() as u64, MFD_CLOEXEC | MFD_ALLOW_SEALING, 0, 0, 0, 0])
    };
    if fd < 0 {
        return None;
    }
    let file = Fd::new(fd as i32);
    // SAFETY: numbers only
    let ok = unsafe {
        call(number::FTRUNCATE, [fd as u64, len as u64, 0, 0, 0, 0]) == 0
            && call(number::FCNTL, [fd as u64, F_ADD_SEALS, SEAL_SHRINK | SEAL_GROW | SEAL_SEAL, 0, 0, 0]) == 0
    };
    ok.then_some(file)
}

/// Another descriptor of the same file.
pub fn duplicate(file: &Fd) -> Option<Fd> {
    // SAFETY: numbers only
    let fd = unsafe { call(number::DUP, [file.number as u64, 0, 0, 0, 0, 0]) };
    (fd >= 0).then(|| Fd::new(fd as i32))
}

/// Map `len` bytes of a memory file to read them, for the rest of the process's life. Refused for a file that could
/// be made shorter: touching a page that is gone would end the process. The descriptor is closed.
pub fn map(file: Fd, len: usize) -> Option<*const u8> {
    const PROT_READ: u64 = 1;
    const MAP_SHARED: u64 = 1;
    let fd = file.number as u64;
    // SAFETY: numbers only; a new mapping at an address of the system's choice
    let at = unsafe {
        let seals = call(number::FCNTL, [fd, F_GET_SEALS, 0, 0, 0, 0]);
        if seals < 0 || seals as u64 & SEAL_SHRINK == 0 {
            return None;
        }
        call(number::MMAP, [0, len as u64, PROT_READ, MAP_SHARED, fd, 0])
    };
    (at > 0).then_some(at as usize as *const u8)
}

/// A new pipe: the end that reads and the end that writes.
pub fn pipe() -> Option<(Fd, Fd)> {
    let mut ends = [0i32; 2];
    // SAFETY: room for the two numbers
    let r = unsafe { call(number::PIPE2, [ends.as_mut_ptr() as u64, 0, 0, 0, 0, 0]) };
    (r == 0).then(|| (Fd::new(ends[0]), Fd::new(ends[1])))
}
