//! Random numbers for ring (through the getrandom crate) come from the kernel generator, on both architectures from
//! the one function `fill`. It never falls back to anything weaker: while the kernel generator has no hardware
//! entropy every request fails, and with it the TLS handshake.
//!
//! How getrandom reaches `fill` depends on the Rust target of the programs (docs/network/https-design.md):
//! a bare-metal target (ARM64) takes the registered custom backend; a `*-linux-*` target (amd64) has a fixed
//! backend that calls `syscall(SYS_getrandom, ...)` of a C library, so those two symbols are provided here.

/// True once the kernel generator has been seeded with hardware entropy.
pub(crate) fn ready() -> bool {
    meokit::random::bytes::<1>().is_some()
}

fn fill(dest: &mut [u8]) -> core::result::Result<(), getrandom::Error> {
    if meokit::random::fill(dest) {
        Ok(())
    } else {
        Err(getrandom::Error::UNSUPPORTED)
    }
}

getrandom::register_custom_getrandom!(fill);

/// The one system call the Linux backend of getrandom makes; anything else is refused. The crate is built with
/// `linux_disable_fallback`, so a failure here is the caller's failure: it never turns to /dev/urandom.
#[cfg(target_os = "linux")]
mod libc_symbols {
    use core::ffi::{c_int, c_long};

    const SYS_GETRANDOM: c_long = 318; // x86-64
    const EIO: c_int = 5;
    const ENOSYS: c_int = 38;

    // errno is the C library's (user/lib/thread.c): each thread's own
    extern "C" {
        fn __errno_location() -> *mut c_int;
    }

    fn set_errno(error: c_int) {
        // SAFETY: the library's errno of this thread
        unsafe { *__errno_location() = error };
    }

    /// # Safety
    /// As getrandom(2): `buf` is valid for `len` bytes of writes.
    #[no_mangle]
    unsafe extern "C" fn syscall(number: c_long, buf: *mut u8, len: usize, _flags: u32) -> c_long {
        if number != SYS_GETRANDOM {
            set_errno(ENOSYS);
            return -1;
        }
        // SAFETY: the caller's contract; an empty request may come with any pointer.
        let dest = if len == 0 { &mut [][..] } else { unsafe { core::slice::from_raw_parts_mut(buf, len) } };
        if super::fill(dest).is_err() {
            set_errno(EIO);
            return -1;
        }
        len as c_long
    }
}
