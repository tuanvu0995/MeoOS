//! Packages and system updates for programs (docs/packages/packages.md, docs/system/updates.md): what the Software app, System
//! Settings and the `pkg` command share, so that each does it in one way.
//!
//! - `pkg`: installed apps, bindings to the one installer in the kernel (kernel/pkg.c)
//! - `update`: the A/B system updates of the kernel (kernel/update.c)
//! - `admin`: how a program gets an administrator's approval for what it asks the kernel to do
//! - with the feature `net`: `repo` (repositories), `drivers`, `codecs` and `reader`, the sandboxed list reader
//!
//! The kernel decides what may be installed; this crate only prepares requests, asks for the approval and reports.

#![no_std]

extern crate alloc;

pub mod admin;
pub mod pkg;
pub mod update;

#[cfg(feature = "net")]
pub mod codecs;
#[cfg(feature = "net")]
pub mod drivers;
#[cfg(feature = "net")]
pub mod firmware;
#[cfg(feature = "net")]
pub mod reader;
#[cfg(feature = "net")]
pub mod repo;

use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::c_int;

extern "C" {
    fn sha256_init(s: *mut Sha256);
    fn sha256_update(s: *mut Sha256, data: *const u8, n: usize);
    fn sha256_final(s: *mut Sha256, out: *mut u8);
    fn vfs_write(fd: c_int, buf: *const u8, n: u32) -> c_int;
}

/// `struct sha256` of include/sha256.h: the C library's SHA-256, which the kernel checks against.
#[repr(C)]
pub(crate) struct Sha256 {
    h: [u32; 8],
    len: u64,
    buf: [u8; 64],
}

impl Sha256 {
    pub(crate) fn new() -> Sha256 {
        let mut s = Sha256 { h: [0; 8], len: 0, buf: [0; 64] };
        unsafe { sha256_init(&mut s) };
        s
    }

    pub(crate) fn add(&mut self, data: &[u8]) {
        unsafe { sha256_update(self, data.as_ptr(), data.len()) };
    }

    pub(crate) fn end(mut self) -> [u8; 32] {
        let mut out = [0u8; 32];
        unsafe { sha256_final(&mut self, out.as_mut_ptr()) };
        out
    }
}

pub(crate) fn digest(data: &[u8]) -> [u8; 32] {
    let mut s = Sha256::new();
    s.add(data);
    s.end()
}

/// Lowercase hexadecimal, as targets of approvals and the lists write hashes.
pub fn hex(b: &[u8]) -> String {
    use core::fmt::Write;
    let mut s = String::with_capacity(2 * b.len());
    for x in b {
        let _ = write!(s, "{x:02x}");
    }
    s
}

/// A string for C: with its 0 at the end.
pub(crate) fn z(s: &str) -> Vec<u8> {
    let mut v = Vec::from(s.as_bytes());
    v.push(0);
    v
}

/// A C string of a fixed buffer, up to its first 0.
pub(crate) fn text(b: &[u8]) -> String {
    let n = b.iter().position(|&c| c == 0).unwrap_or(b.len());
    String::from_utf8_lossy(&b[..n]).into_owned()
}

/// Write all of `data` to an open descriptor; nothing to do about a reader that has gone.
pub fn write_all(fd: c_int, mut data: &[u8]) {
    while !data.is_empty() {
        let done = unsafe { vfs_write(fd, data.as_ptr(), data.len().min(0x10000) as u32) };
        if done <= 0 {
            return;
        }
        data = &data[done as usize..];
    }
}
