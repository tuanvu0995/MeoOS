//! Host test program for the Rust SSH client: the client's own source files (rust/meokit/src/ssh.rs and
//! rust/c3apps/src/apps/ssh.rs), compiled unchanged for the development computer, on a stand-in for the system (`Host`,
//! below) and the host build of the C library. Not part of the OS image. tools/ssh-host/run.py drives it.
//!
//!   rclient ssh [-p port] [-i keyfile] [-t|-T] [user@]host [command...]
//!   rclient ssh-keygen [-f file]
//!
//! Questions are answered on standard input, one line each; what follows is the command's input.
//! HOME decides where ~/.ssh is. SSH_TEST_SIZE=cols,rows sets the "window", SSH_TEST_REKEY=bytes makes the
//! client ask for new keys that often, SSH_TEST_BACKGROUND=1 pretends that nobody can be asked.
#![allow(dead_code)] // the client's files are included whole; this program does not use all of them
extern crate alloc;
extern crate self as meokit; // the client says `meokit::ssh`: here that is the `ssh` module below

#[path = "../../../rust/c3apps/src/apps/ssh.rs"]
mod client;
#[path = "../../../sdk/rust/meokit/src/ssh.rs"]
mod ssh;

use client::{ConnectError, Input, Key, Os, Stat, User};
use std::ffi::CStr;
use std::io::{Read, Write};
use std::net::{TcpStream, ToSocketAddrs};
use std::os::fd::{FromRawFd, IntoRawFd};
use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt, PermissionsExt};
use std::time::{Duration, Instant};

#[repr(C)]
struct PollFd {
    fd: i32,
    events: i16,
    revents: i16,
}
extern "C" {
    fn poll(fds: *mut PollFd, n: u32, timeout_ms: i32) -> i32;
    fn read(fd: i32, buf: *mut std::ffi::c_void, n: usize) -> isize;
    fn getuid() -> u32;
    static ssh_layout: [usize; 12];
}

struct Host {
    start: Instant,
    input_ended: bool,
}

impl Host {
    /// One read from standard input without waiting: Some(0) is its end, None "nothing now".
    fn stdin_now(&mut self, buf: &mut [u8]) -> Option<usize> {
        let mut p = PollFd { fd: 0, events: 1, revents: 0 };
        if self.input_ended || unsafe { poll(&mut p, 1, 0) } <= 0 {
            return None;
        }
        let n = unsafe { read(0, buf.as_mut_ptr().cast(), buf.len()) };
        if n <= 0 {
            self.input_ended = true;
        }
        Some(n.max(0) as usize)
    }
    fn create(path: &str, mode: u32, append: bool) -> Option<std::fs::File> {
        let f = std::fs::OpenOptions::new().write(true).create(true).append(append).truncate(!append).mode(mode).open(path).ok()?;
        if !append {
            f.set_permissions(std::fs::Permissions::from_mode(mode)).ok()?; // an existing file keeps its mode otherwise
        }
        Some(f)
    }
}

impl Os for Host {
    fn print(&mut self, text: &str) {
        self.write(text.as_bytes());
    }
    fn write(&mut self, data: &[u8]) {
        let mut out = std::io::stdout();
        let _ = out.write_all(data);
        let _ = out.flush();
    }
    fn interactive(&mut self) -> bool {
        std::env::var("SSH_TEST_BACKGROUND").is_err()
    }
    fn read_line(&mut self, prompt: &str, _echo: bool) -> Option<ssh::Secret> {
        self.print(prompt);
        let mut line = Vec::new();
        loop {
            let mut b = [0u8; 1]; // byte by byte: what follows the line is the command's input
            if unsafe { read(0, b.as_mut_ptr().cast(), 1) } <= 0 {
                self.input_ended = true;
                return if line.is_empty() { None } else { Some(ssh::Secret::new(line)) };
            }
            if b[0] == b'\n' {
                self.print("\n");
                return Some(ssh::Secret::new(line));
            }
            line.push(b[0]);
        }
    }
    fn raw(&mut self, _on: bool) {}
    fn key(&mut self) -> Key {
        let mut b = [0u8; 1];
        match self.stdin_now(&mut b) {
            Some(1) => Key::Byte(b[0]),
            _ => Key::None, // the end of the test's input is not a lost terminal
        }
    }
    fn window_size(&mut self) -> (u32, u32) {
        let size = std::env::var("SSH_TEST_SIZE").unwrap_or_default();
        let mut parts = size.split(',').filter_map(|v| v.parse().ok());
        (parts.next().unwrap_or(80), parts.next().unwrap_or(24))
    }
    fn input(&mut self, buf: &mut [u8]) -> Input {
        if self.input_ended {
            return Input::End;
        }
        match self.stdin_now(buf) {
            Some(0) => Input::End,
            Some(n) => Input::Data(n),
            None => Input::None,
        }
    }
    fn now_ms(&mut self) -> u32 {
        self.start.elapsed().as_millis() as u32
    }
    fn sleep_ms(&mut self, ms: u32) {
        std::thread::sleep(Duration::from_millis(ms as u64));
    }
    fn random(&mut self, buf: &mut [u8]) -> bool {
        std::fs::File::open("/dev/urandom").and_then(|mut f| f.read_exact(buf)).is_ok()
    }
    fn user(&mut self) -> Option<User> {
        Some(User { name: std::env::var("USER").ok()?, home: std::env::var("HOME").ok()?, uid: unsafe { getuid() } })
    }
    fn stat(&mut self, path: &str) -> Option<Stat> {
        let m = std::fs::metadata(path).ok()?;
        Some(Stat { is_dir: m.is_dir(), uid: m.uid(), mode: m.mode() & 0o7777 })
    }
    fn read_file(&mut self, path: &str, max: usize) -> Option<Vec<u8>> {
        std::fs::read(path).ok().filter(|data| data.len() < max)
    }
    fn write_file(&mut self, path: &str, data: &[u8], mode: u32) -> bool {
        Host::create(path, mode, false).map(|mut f| f.write_all(data).is_ok()).unwrap_or(false)
    }
    fn append_file(&mut self, path: &str, data: &[u8], mode: u32) -> bool {
        Host::create(path, mode, true).map(|mut f| f.write_all(data).is_ok()).unwrap_or(false)
    }
    fn make_dir(&mut self, path: &str, mode: u32) -> bool {
        std::fs::DirBuilder::new().mode(mode).create(path).is_ok()
    }
    fn remove(&mut self, path: &str) {
        let _ = std::fs::remove_file(path);
    }
    fn connect(&mut self, host: &str, port: u16, timeout_ms: u32) -> Result<i32, ConnectError> {
        let addr = (host, port).to_socket_addrs().ok().and_then(|mut a| a.next()).ok_or(ConnectError::Resolve)?;
        let s = TcpStream::connect_timeout(&addr, Duration::from_secs(10)).map_err(|_| ConnectError::Connect)?;
        let _ = s.set_write_timeout(Some(Duration::from_millis(timeout_ms as u64)));
        Ok(s.into_raw_fd())
    }
    fn close(&mut self, fd: i32) {
        drop(unsafe { TcpStream::from_raw_fd(fd) });
    }
    fn version(&mut self) -> &'static CStr {
        c"SSH-2.0-MeoOS_hosttest_rust"
    }
    fn rekey_bytes(&mut self) -> Option<u32> {
        std::env::var("SSH_TEST_REKEY").ok()?.parse().ok()
    }
}

fn main() {
    // the hand-written mirror of the C structures must agree with the C compiler, or nothing below means anything
    if ssh::layout() != unsafe { ssh_layout } {
        eprintln!("sdk/rust/meokit/src/ssh.rs does not match sdk/include/ssh.h: rust {:?}, C {:?}", ssh::layout(), unsafe { ssh_layout });
        std::process::exit(99);
    }
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut host = Host { start: Instant::now(), input_ended: false };
    let code = match args.first().map(String::as_str) {
        Some("ssh") => client::main(&mut host, &args),
        Some("ssh-keygen") => client::keygen_main(&mut host, &args),
        Some("layout") => 0,
        _ => {
            eprintln!("usage: rclient ssh ... | rclient ssh-keygen ... | rclient layout");
            2
        }
    };
    std::process::exit(if code == -2 { 2 } else { code });
}
