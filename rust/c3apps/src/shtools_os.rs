//! What rust/shtools needs from the system: its `Sys` over the calls of a process. See docs/system/text-tools.md.

use crate::arcfs::{self, Fd};
use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int};
use meokit::pathparts::split_entry;
use meokit::fs;
use meokit::process::{Command, Stdio};
use shtools::{Error, Meta, Result, Stream, Sys, Task, Terminal};

extern "C" {
    // user/include/c3os.h
    fn vfs_create_private(path: *const c_char) -> c_int;
    fn vfs_mkdir_private(path: *const c_char) -> c_int;
    fn getenv(name: *const c_char) -> *const c_char;
    fn tty_open() -> c_int;
    fn tty_size(fd: c_int, rows: *mut c_int, cols: *mut c_int) -> c_int;
}

/// The terminal behind this program (proc/sys_tty.c). It stays open until the program ends.
struct Keys(Fd);

impl Terminal for Keys {
    fn size(&mut self) -> (usize, usize) {
        let (mut rows, mut cols) = (0, 0);
        if unsafe { tty_size(self.0.raw(), &mut rows, &mut cols) } < 0 || rows <= 0 || cols <= 0 {
            return (24, 80);
        }
        (rows as usize, cols as usize)
    }
    fn read_key(&mut self) -> Option<u8> {
        let mut byte = [0u8];
        let n = self.0.read(&mut byte).ok()?;
        (n == 1).then_some(byte[0])
    }
}

fn cstr(s: &str) -> Vec<u8> {
    let mut v = Vec::from(s.as_bytes());
    v.push(0);
    v
}

fn file_error(e: fs::Error) -> Error {
    Error(e.message())
}

fn stream_error(e: archive::Error) -> Error {
    Error(arcfs::reason(&e))
}

struct Open(Fd);

impl Stream for Open {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize> {
        self.0.read(buf).map_err(stream_error)
    }
    fn write_all(&mut self, data: &[u8]) -> Result<()> {
        self.0.write_all(data).map_err(stream_error)
    }
}

/// The text of a file of /proc.
fn text(path: &str) -> Result<String> {
    let bytes = fs::read(path).map_err(file_error)?;
    Ok(String::from_utf8_lossy(&bytes).into_owned())
}

/// The column `name` of a table whose first line names the columns.
fn column(header: &str, name: &str) -> Option<usize> {
    header.split_ascii_whitespace().position(|c| c == name)
}

pub struct System;

impl Sys for System {
    fn open(&mut self, path: &str) -> Result<Box<dyn Stream>> {
        Ok(Box::new(Open(Fd::open_read(path).map_err(stream_error)?)))
    }
    fn create(&mut self, path: &str) -> Result<Box<dyn Stream>> {
        Ok(Box::new(Open(Fd::create_or_empty(path).map_err(stream_error)?)))
    }
    fn create_private(&mut self, path: &str) -> Result<()> {
        let r = unsafe { vfs_create_private(cstr(path).as_ptr() as *const c_char) };
        if r < 0 {
            Err(file_error(fs::Error(r)))
        } else {
            Ok(())
        }
    }
    fn create_private_dir(&mut self, path: &str) -> Result<()> {
        let r = unsafe { vfs_mkdir_private(cstr(path).as_ptr() as *const c_char) };
        if r < 0 {
            Err(file_error(fs::Error(r)))
        } else {
            Ok(())
        }
    }
    fn create_dir(&mut self, path: &str) -> Result<()> {
        fs::create_dir(path).map_err(file_error)
    }
    fn read_dir(&mut self, path: &str) -> Result<Vec<(String, bool)>> {
        let entries = fs::read_dir(path).map_err(file_error)?;
        Ok(entries.into_iter().filter(|e| e.name != "." && e.name != "..").map(|e| (e.name, e.is_dir)).collect())
    }
    fn run(&mut self, args: &[String]) -> Result<i32> {
        let mut command = Command::new(&args[0]);
        command.args(&args[1..]).stdin(Stdio::Inherit).stdout(Stdio::Inherit).stderr(Stdio::Inherit);
        let failed = |e: meokit::process::Error| Error(file_error(fs::Error(-e.errno())).0);
        let status = command.spawn().map_err(failed)?.wait().map_err(failed)?;
        Ok(status.code().unwrap_or(128))
    }
    fn stat(&mut self, path: &str) -> Result<Option<Meta>> {
        match fs::metadata(path) {
            Ok(m) => Ok(Some(Meta { is_dir: m.is_dir, is_link: m.is_link, size: m.size, mode: m.mode })),
            Err(e) if e == fs::Error::NOT_FOUND => Ok(None),
            Err(e) => Err(file_error(e)),
        }
    }
    fn set_mode(&mut self, path: &str, mode: u16) -> Result<()> {
        fs::set_mode(path, mode).map_err(file_error)
    }
    fn remove(&mut self, path: &str) -> Result<()> {
        fs::remove(path).map_err(file_error)
    }
    fn real_path(&mut self, path: &str) -> String {
        // a "/" at the end asks for the folder a link there leads to; otherwise the last name stays itself
        let real = match split_entry(path) {
            Some((folder, name)) if !path.ends_with('/') => fs::canonicalize(folder).map(|real| fs::join(&real, name)),
            _ => fs::canonicalize(path),
        };
        real.unwrap_or_else(|_| String::from(path))
    }
    fn resolved(&mut self, path: &str) -> Option<String> {
        fs::canonicalize(path).ok()
    }
    fn read_link(&mut self, path: &str) -> Option<String> {
        fs::read_link(path).ok()
    }
    fn remove_exact(&mut self, path: &str) -> Result<()> {
        let (folder, name) = split_entry(path).ok_or_else(|| file_error(fs::Error(-22)))?;
        let folder = fs::Folder::open(folder).map_err(file_error)?;
        let is_dir = folder.metadata(name).map_err(file_error)?.is_dir;
        let done = if is_dir { folder.remove_dir(name) } else { folder.remove_file(name) };
        done.map_err(file_error)
    }
    fn rename(&mut self, from: &str, to: &str) -> Result<()> {
        fs::rename(from, to).map_err(file_error)
    }
    fn current_dir(&mut self) -> String {
        arcfs::current_dir()
    }
    fn env(&mut self, name: &str) -> Option<String> {
        let p = unsafe { getenv(cstr(name).as_ptr() as *const c_char) };
        if p.is_null() {
            return None;
        }
        let value = unsafe { core::ffi::CStr::from_ptr(p) };
        Some(String::from_utf8_lossy(value.to_bytes()).into_owned())
    }
    fn random(&mut self, buf: &mut [u8]) -> bool {
        meokit::random::fill(buf)
    }
    fn tasks(&mut self) -> Result<Vec<Task>> {
        let (tasks, procs) = (text("/proc/tasks")?, text("/proc/procs").unwrap_or_default());
        let mut lines = tasks.lines();
        let header = lines.next().unwrap_or("");
        let columns = ["PID", "SERIAL", "UID", "NAME", "PRI"].map(|c| column(header, c));
        let [Some(pid), Some(serial), Some(uid), Some(name), Some(priority)] = columns else {
            return Err(Error(String::from("/proc/tasks: unknown format")));
        };
        let mut out = Vec::new();
        for line in lines {
            let field: Vec<&str> = line.split_ascii_whitespace().collect();
            let number = |i: usize| field.get(i).and_then(|f| f.parse::<u32>().ok());
            let (Some(pid), Some(serial), Some(uid), Some(name)) =
                (number(pid), number(serial), number(uid), field.get(name))
            else {
                continue;
            };
            if number(priority) == Some(0) {
                continue; // the idle tasks
            }
            // the program of a process is the last column of its line in /proc/procs
            let id = field[0];
            let path = procs
                .lines()
                .find(|l| l.split_ascii_whitespace().next() == Some(id))
                .and_then(|l| l.split_ascii_whitespace().next_back())
                .filter(|p| p.starts_with('/'))
                .unwrap_or("");
            out.push(Task { pid, serial, uid, name: String::from(*name), path: String::from(path) });
        }
        Ok(out)
    }
    fn kill(&mut self, pid: u32, serial: u32) -> Result<()> {
        meokit::sys::end_task(pid as i32, Some(serial)).map_err(|e| Error(String::from(e)))
    }
    fn own_pid(&mut self) -> u32 {
        arcfs::process_id()
    }
    fn stdin(&mut self) -> Box<dyn Stream> {
        Box::new(Open(Fd::stdin()))
    }
    fn stdout(&mut self) -> Box<dyn Stream> {
        Box::new(Open(Fd::stdout()))
    }
    fn stderr(&mut self) -> Box<dyn Stream> {
        Box::new(Open(Fd::stderr()))
    }
    fn terminal(&mut self) -> Option<Box<dyn Terminal>> {
        let fd = unsafe { tty_open() };
        (fd >= 0).then(|| Box::new(Keys(Fd::from_raw(fd))) as Box<dyn Terminal>)
    }
}
