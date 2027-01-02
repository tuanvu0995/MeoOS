//! The program `awk` of MeoOS: the [`awk::Os`] of the library over the calls of a process. See docs/system/awk.md.
#![no_std]
#![no_main]

extern crate alloc;

use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int};
use meokit::fs::{File, Mode};

extern "C" {
    // user/include/c3os.h and the C library of a process
    fn vfs_read(fd: c_int, buf: *mut u8, n: u32) -> c_int;
    fn vfs_write(fd: c_int, buf: *const u8, n: u32) -> c_int;
    fn getenv(name: *const c_char) -> *const c_char;
    fn exit(status: c_int) -> !;
}

/// One of the three standard descriptors.
struct Standard(c_int);

impl awk::Read for Standard {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, String> {
        // SAFETY: writes at most `buf.len()` bytes into `buf`
        let n = unsafe { vfs_read(self.0, buf.as_mut_ptr(), buf.len() as u32) };
        usize::try_from(n).map_err(|_| meokit::fs::Error(n).message())
    }
}

impl awk::Write for Standard {
    fn write(&mut self, mut data: &[u8]) -> Result<(), String> {
        while !data.is_empty() {
            // SAFETY: reads at most `data.len()` bytes of `data`
            let n = unsafe { vfs_write(self.0, data.as_ptr(), data.len() as u32) };
            if n <= 0 {
                return Err(meokit::fs::Error(n).message());
            }
            data = &data[(n as usize).min(data.len())..];
        }
        Ok(())
    }
}

struct Open(File);

impl awk::Read for Open {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, String> {
        self.0.read(buf).map_err(|e| e.message())
    }
}

impl awk::Write for Open {
    fn write(&mut self, data: &[u8]) -> Result<(), String> {
        self.0.write_all(data).map_err(|e| e.message())
    }
}

struct System;

impl awk::Os for System {
    fn open(&mut self, path: &str) -> Result<Box<dyn awk::Read>, String> {
        File::open(path, Mode::Read).map(|f| Box::new(Open(f)) as Box<dyn awk::Read>).map_err(|e| e.message())
    }
    fn create(&mut self, path: &str, append: bool) -> Result<Box<dyn awk::Write>, String> {
        let mode = if append { Mode::Append } else { Mode::Write };
        File::open(path, mode).map(|f| Box::new(Open(f)) as Box<dyn awk::Write>).map_err(|e| e.message())
    }
    fn stdin(&mut self) -> Box<dyn awk::Read> {
        Box::new(Standard(0))
    }
    fn stdout(&mut self) -> Box<dyn awk::Write> {
        Box::new(Standard(1))
    }
    fn stderr(&mut self) -> Box<dyn awk::Write> {
        Box::new(Standard(2))
    }
    fn env(&mut self, name: &str) -> Option<String> {
        let name = [name.as_bytes(), &[0]].concat();
        // SAFETY: `name` ends with a NUL; the result is NUL-terminated or null
        unsafe {
            let value = getenv(name.as_ptr() as *const c_char);
            (!value.is_null()).then(|| String::from_utf8_lossy(core::ffi::CStr::from_ptr(value).to_bytes()).into_owned())
        }
    }
    fn seconds(&mut self) -> u64 {
        u64::from(meokit::sys::now_ms() / 1000)
    }
}

meokit::app!(start);

/// `meokit::app!` returns 0; awk ends with a status of its own.
fn start(args: Vec<String>) {
    let status = awk::run(&mut System, args.get(1..).unwrap_or_default());
    // SAFETY: ends this process; everything awk wrote is flushed and its files are closed
    unsafe { exit(status) }
}
