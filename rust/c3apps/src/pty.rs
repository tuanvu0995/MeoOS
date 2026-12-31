//! Pseudo-terminals (include/pty.h, through the system calls in user/lib/pty.c): run a shell session whose
//! terminal is this app.

use alloc::ffi::CString;
use core::ffi::{c_char, c_int, c_void};

extern "C" {
    fn pty_open() -> c_int;
    fn pty_close(h: c_int);
    fn pty_read(h: c_int, buf: *mut c_void, n: c_int, timeout_ms: u32) -> c_int;
    fn pty_write(h: c_int, buf: *const c_void, n: c_int) -> c_int;
    fn pty_set_winsize(h: c_int, cols: c_int, rows: c_int) -> c_int;
    fn pty_spawn(h: c_int, line: *const c_char) -> c_int;
    fn pty_spawn_in(h: c_int, dir: *const c_char) -> c_int;
}

/// The master end of a pty. Dropping it hangs up the session.
pub struct Pty(c_int);

impl Pty {
    pub fn open() -> Option<Pty> {
        let h = unsafe { pty_open() };
        if h < 0 { None } else { Some(Pty(h)) }
    }
    /// Start an interactive shell on the slave end. Returns false if no task could be created.
    pub fn spawn_shell(&self) -> bool {
        unsafe { pty_spawn(self.0, core::ptr::null()) >= 0 }
    }
    /// The same, with the shell starting in the folder `dir` (an absolute path). The system starts it in home
    /// when the folder cannot be entered.
    pub fn spawn_shell_in(&self, dir: &str) -> bool {
        let Ok(dir) = CString::new(dir) else { return self.spawn_shell() };
        unsafe { pty_spawn_in(self.0, dir.as_ptr()) >= 0 }
    }
    pub fn set_size(&self, cols: usize, rows: usize) {
        unsafe { pty_set_winsize(self.0, cols as c_int, rows as c_int) };
    }
    /// Output of the session: Some(n) bytes (0 = nothing within the timeout), None = the session ended.
    pub fn read(&self, buf: &mut [u8], timeout_ms: u32) -> Option<usize> {
        let n = unsafe { pty_read(self.0, buf.as_mut_ptr() as *mut c_void, buf.len() as c_int, timeout_ms) };
        if n < 0 { None } else { Some(n as usize) }
    }
    /// Keys for the session. Returns how many bytes were accepted (the key buffer is small).
    pub fn write(&self, data: &[u8]) -> usize {
        let n = unsafe { pty_write(self.0, data.as_ptr() as *const c_void, data.len() as c_int) };
        n.max(0) as usize
    }
}

impl Drop for Pty {
    fn drop(&mut self) {
        unsafe { pty_close(self.0) }
    }
}
