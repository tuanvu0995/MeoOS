//! What the SSH client (ssh.rs) needs from the system, for a program that runs as a process: the calls of
//! the C library for apps (user/lib, libc3.a). The terminal is the process's own (descriptors 0 and 1, lent
//! by the shell that started it); the SSH library's own needs are in user/ssh/ssh_port.c (libssh.a).

use super::ssh::{ConnectError, Input, Key, Os, Stat, User};
use meokit::ssh::Secret;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int, c_void, CStr};

const VO_WRITE: c_int = 2;
const VO_CREAT: c_int = 4;
const VO_TRUNC: c_int = 8;
const VO_APPEND: c_int = 16;

extern "C" {
    // user/include/c3os.h
    fn console_write(text: *const u8, n: usize);
    fn getchar() -> c_int;
    fn key_pressed() -> bool;
    fn app_input_ended() -> bool;
    fn app_raw(on: bool);
    fn app_in_background() -> bool;
    fn getuid() -> c_int;
    fn pty_get_winsize(fd: c_int, cols: *mut c_int, rows: *mut c_int) -> c_int;
    fn vfs_open(path: *const c_char, flags: c_int) -> c_int;
    fn vfs_write(fd: c_int, buf: *const c_void, n: u32) -> c_int;
    fn vfs_close(fd: c_int) -> c_int;
    fn vfs_chmod(path: *const c_char, mode: u16) -> c_int;
    fn vfs_mkdir(path: *const c_char) -> c_int;
}

fn cpath(path: &str) -> Vec<u8> {
    let mut v = Vec::from(path.as_bytes());
    v.push(0);
    v
}

pub struct Process;

impl Process {
    pub fn new() -> Process {
        Process
    }

    fn write_to(path: &str, data: &[u8], mode: u32, flags: c_int) -> bool {
        let p = cpath(path);
        unsafe {
            let existed = meokit::fs::exists(path);
            let fd = vfs_open(p.as_ptr() as *const c_char, VO_WRITE | VO_CREAT | flags);
            if fd < 0 {
                return false;
            }
            // before the first byte goes in, so that a secret is never readable by others
            if !existed || flags & VO_TRUNC != 0 {
                vfs_chmod(p.as_ptr() as *const c_char, mode as u16);
            }
            let ok = vfs_write(fd, data.as_ptr() as *const c_void, data.len() as u32) == data.len() as c_int;
            vfs_close(fd);
            ok
        }
    }
}

impl Default for Process {
    fn default() -> Self {
        Process::new()
    }
}

impl Os for Process {
    fn print(&mut self, text: &str) {
        self.write(text.as_bytes());
    }
    fn write(&mut self, data: &[u8]) {
        unsafe { console_write(data.as_ptr(), data.len()) }
    }
    fn interactive(&mut self) -> bool {
        !unsafe { app_in_background() }
    }
    /// A line typed at the terminal, edited here: the terminal's own line input always echoes, and a
    /// password must not be shown.
    fn read_line(&mut self, prompt: &str, echo: bool) -> Option<Secret> {
        if unsafe { app_in_background() } {
            return None;
        }
        self.print(prompt);
        let mut line = Secret::new(Vec::with_capacity(128));
        unsafe { app_raw(true) };
        let mut last = 0;
        let done = loop {
            let ch = unsafe { getchar() };
            if ch == b'\n' as c_int && last == b'\r' as c_int {
                last = ch;
                continue; // the second half of a line end
            }
            last = ch;
            match ch {
                c if c < 0 || c == 3 || c == 4 => break false, // terminal gone, Ctrl-C, Ctrl-D
                c if c == b'\r' as c_int || c == b'\n' as c_int => break true,
                0x7f | 0x08 => {
                    if line.pop() && echo {
                        self.write(b"\x08 \x08");
                    }
                }
                c if (0x20..0x7f).contains(&c) && line.bytes().len() < 127 => {
                    line.push(c as u8);
                    if echo {
                        self.write(&[c as u8]);
                    }
                }
                _ => {}
            }
        };
        unsafe { app_raw(false) };
        self.write(b"\r\n");
        done.then_some(line)
    }
    fn raw(&mut self, on: bool) {
        unsafe { app_raw(on) }
    }
    fn key(&mut self) -> Key {
        unsafe {
            if !key_pressed() {
                return if app_in_background() { Key::Gone } else { Key::None };
            }
            match getchar() {
                c if c < 0 => Key::Gone,
                c => Key::Byte(c as u8),
            }
        }
    }
    fn window_size(&mut self) -> (u32, u32) {
        let (mut cols, mut rows) = (0, 0);
        if unsafe { pty_get_winsize(0, &mut cols, &mut rows) } != 0 || cols < 1 || rows < 1 {
            return (80, 24);
        }
        (cols as u32, rows as u32)
    }
    /// Standard input without waiting: what is there now, or the news that nothing more will come.
    fn input(&mut self, buf: &mut [u8]) -> Input {
        let mut n = 0;
        unsafe {
            while n < buf.len() && key_pressed() {
                let ch = getchar();
                if ch < 0 {
                    break;
                }
                buf[n] = ch as u8;
                n += 1;
            }
            if n > 0 {
                Input::Data(n)
            } else if app_input_ended() {
                Input::End
            } else {
                Input::None
            }
        }
    }
    fn now_ms(&mut self) -> u32 {
        meokit::sys::now_ms()
    }
    fn sleep_ms(&mut self, ms: u32) {
        meokit::sys::sleep_ms(ms)
    }
    fn random(&mut self, buf: &mut [u8]) -> bool {
        meokit::random::fill(buf) // the kernel generator; false until it is seeded, never a weaker source
    }
    /// The account of this process, from its user number and /etc/passwd (name:x:uid:gid:text:home:shell).
    fn user(&mut self) -> Option<User> {
        let uid = unsafe { getuid() };
        let passwd = meokit::fs::read_to_string("/etc/passwd").ok()?;
        for line in passwd.lines() {
            let f: Vec<&str> = line.split(':').collect();
            if f.len() >= 6 && f[2].parse::<c_int>() == Ok(uid) {
                return Some(User { name: String::from(f[0]), home: String::from(f[5]), uid: uid as u32 });
            }
        }
        None
    }
    fn stat(&mut self, path: &str) -> Option<Stat> {
        let meta = meokit::fs::metadata(path).ok()?;
        Some(Stat { is_dir: meta.is_dir, uid: meta.uid as u32, mode: meta.mode as u32 & 0o7777 })
    }
    fn read_file(&mut self, path: &str, max: usize) -> Option<Vec<u8>> {
        meokit::fs::read(path).ok().filter(|data| data.len() < max)
    }
    fn write_file(&mut self, path: &str, data: &[u8], mode: u32) -> bool {
        Process::write_to(path, data, mode, VO_TRUNC)
    }
    fn append_file(&mut self, path: &str, data: &[u8], mode: u32) -> bool {
        Process::write_to(path, data, mode, VO_APPEND)
    }
    fn make_dir(&mut self, path: &str, mode: u32) -> bool {
        let p = cpath(path);
        unsafe { vfs_mkdir(p.as_ptr() as *const c_char) == 0 && vfs_chmod(p.as_ptr() as *const c_char, mode as u16) == 0 }
    }
    fn remove(&mut self, path: &str) {
        let _ = meokit::fs::remove(path);
    }
    fn connect(&mut self, host: &str, port: u16, timeout_ms: u32) -> Result<i32, ConnectError> {
        let ip = meokit::net::resolve(host).ok_or(ConnectError::Resolve)?;
        let s = meokit::net::TcpStream::connect_ip(ip, port).map_err(|_| ConnectError::Connect)?;
        s.set_timeout(timeout_ms);
        Ok(s.into_raw_fd())
    }
    fn close(&mut self, fd: i32) {
        drop(unsafe { meokit::net::TcpStream::from_raw_fd(fd) });
    }
    fn version(&mut self) -> &'static CStr {
        c"SSH-2.0-c3os"
    }
}
