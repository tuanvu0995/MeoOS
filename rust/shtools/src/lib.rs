//! The commands diff, patch, cmp, expr, realpath, readlink, mktemp, base64, md5sum, sha256sum, pgrep, pkill,
//! killall, nproc, od, comm, paste, nl, rev, tac, split, less and more.
//! They are one program that looks at the name it was called by. Everything they need from the system is the
//! trait [`Sys`], so they run and are tested on any computer. See docs/system/text-tools.md.
#![no_std]

extern crate alloc;

mod args;
mod diff;
mod digest;
mod expr;
mod files;
mod find;
mod grep;
mod lines;
mod pager;
mod patch;
// meokit's, so that there is one way to take a path apart
#[path = "../../../sdk/rust/meokit/src/pathparts.rs"]
mod pathparts;
mod procs;
mod sed;
mod text;

use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// Why the system refused something, as text for a message.
#[derive(Clone, Debug, PartialEq)]
pub struct Error(pub String);

pub type Result<T> = core::result::Result<T, Error>;

/// An open file or one of the standard streams.
pub trait Stream {
    /// 0 at the end.
    fn read(&mut self, buf: &mut [u8]) -> Result<usize>;
    fn write_all(&mut self, data: &[u8]) -> Result<()>;
}

#[derive(Clone, Copy)]
pub struct Meta {
    pub is_dir: bool,
    /// A symbolic link: `stat` describes the link itself.
    pub is_link: bool,
    pub size: u64,
    pub mode: u16,
}

/// A task of the system, a process or not.
#[derive(Clone)]
pub struct Task {
    pub pid: u32,
    pub serial: u32,
    pub uid: u32,
    pub name: String,
    /// The program file of a process; empty for a task of the kernel.
    pub path: String,
}

/// The terminal behind a command, for the pagers.
pub trait Terminal {
    /// (rows, columns)
    fn size(&mut self) -> (usize, usize);
    /// The next byte typed; `None` when there will be none.
    fn read_key(&mut self) -> Option<u8>;
}

/// What the commands need from the system. Paths may be relative to the working folder.
pub trait Sys {
    fn open(&mut self, path: &str) -> Result<Box<dyn Stream>>;
    /// Create `path` or empty it.
    fn create(&mut self, path: &str) -> Result<Box<dyn Stream>>;
    /// Create an empty file that only its owner can read and write; an error if the name is taken.
    fn create_private(&mut self, path: &str) -> Result<()>;
    /// Create a folder that only its owner can use; an error if the name is taken.
    fn create_private_dir(&mut self, path: &str) -> Result<()>;
    fn create_dir(&mut self, path: &str) -> Result<()>;
    /// (name, is a folder) of every entry, `.` and `..` left out.
    fn read_dir(&mut self, path: &str) -> Result<Vec<(String, bool)>>;
    /// Run a program and wait for it; its exit status. An error when there is no such program.
    fn run(&mut self, args: &[String]) -> Result<i32>;
    /// `None`: there is nothing at the path.
    fn stat(&mut self, path: &str) -> Result<Option<Meta>>;
    /// `path` with the symbolic links before its last name resolved; itself on a system without links.
    fn real_path(&mut self, path: &str) -> String {
        path.into()
    }
    /// `path` with every symbolic link in it resolved, the last name's too; `None` when there is nothing there.
    fn resolved(&mut self, path: &str) -> Option<String> {
        self.stat(path).ok().flatten().map(|_| path.into())
    }
    /// What the symbolic link at `path` says; `None` for anything else.
    fn read_link(&mut self, _path: &str) -> Option<String> {
        None
    }
    /// [`Sys::remove`] that fails when there is a symbolic link among the folders of the path, so that a folder
    /// swapped for one during a walk does not lead the removal elsewhere.
    fn remove_exact(&mut self, path: &str) -> Result<()> {
        self.remove(path)
    }
    fn set_mode(&mut self, path: &str, mode: u16) -> Result<()>;
    fn remove(&mut self, path: &str) -> Result<()>;
    fn rename(&mut self, from: &str, to: &str) -> Result<()>;
    fn current_dir(&mut self) -> String;
    fn env(&mut self, name: &str) -> Option<String>;
    /// False when there are no random bytes to be had.
    fn random(&mut self, buf: &mut [u8]) -> bool;
    fn tasks(&mut self) -> Result<Vec<Task>>;
    fn kill(&mut self, pid: u32, serial: u32) -> Result<()>;
    fn own_pid(&mut self) -> u32;
    fn stdin(&mut self) -> Box<dyn Stream>;
    fn stdout(&mut self) -> Box<dyn Stream>;
    fn stderr(&mut self) -> Box<dyn Stream>;
    /// `None` when the output is not on a terminal that can be asked for keys.
    fn terminal(&mut self) -> Option<Box<dyn Terminal>>;
}

/// One run of a command: the system, its name for messages and its output, collected into large writes.
pub(crate) struct Run<'a> {
    pub sys: &'a mut dyn Sys,
    pub name: &'a str,
    out: Box<dyn Stream>,
    buffer: Vec<u8>,
    pub write_failed: bool,
}

const OUT_BUFFER: usize = 32 * 1024;

impl Run<'_> {
    pub fn print(&mut self, data: &[u8]) {
        self.buffer.extend_from_slice(data);
        if self.buffer.len() >= OUT_BUFFER {
            self.flush();
        }
    }

    pub fn flush(&mut self) {
        if !self.buffer.is_empty() && !self.write_failed && self.out.write_all(&self.buffer).is_err() {
            self.write_failed = true;
        }
        self.buffer.clear();
    }

    /// `name: message` on the error stream.
    pub fn warn(&mut self, message: &str) {
        self.flush();
        let line = format!("{}: {message}\n", self.name);
        let _ = self.sys.stderr().write_all(line.as_bytes());
    }

    /// The input a command names: a file, or `-` for the standard input.
    pub fn input(&mut self, path: &str) -> Result<Box<dyn Stream>> {
        if path == "-" {
            return Ok(self.sys.stdin());
        }
        if self.sys.stat(path)?.is_some_and(|m| m.is_dir) {
            return Err(Error(String::from("Is a directory")));
        }
        self.sys.open(path)
    }

    /// The whole of an input, at most [`MAX_IN_MEMORY`] bytes.
    pub fn read_all(&mut self, path: &str) -> Result<Vec<u8>> {
        let mut stream = self.input(path)?;
        let mut data = Vec::new();
        let mut chunk = alloc::vec![0u8; 64 * 1024];
        loop {
            let n = stream.read(&mut chunk)?;
            if n == 0 {
                return Ok(data);
            }
            if data.len() + n > MAX_IN_MEMORY {
                return Err(Error(String::from("File too large")));
            }
            data.extend_from_slice(&chunk[..n]);
        }
    }
}

/// The largest file that diff and patch hold in memory.
pub const MAX_IN_MEMORY: usize = 64 * 1024 * 1024;

pub const COMMANDS: &[&str] = &[
    "base64", "cmp", "diff", "expr", "md5sum", "mktemp", "patch", "pgrep", "pkill", "readlink", "realpath",
    "sha256sum", "sed", "find", "grep", "comm", "killall", "less", "more", "nl", "nproc", "od", "paste", "rev", "split", "tac",
];

/// Runs the command `args[0]` names; the exit status.
pub fn run(sys: &mut dyn Sys, args: &[String]) -> i32 {
    let name = args.first().map_or("", |a| a.rsplit('/').next().unwrap_or(""));
    let rest = args.get(1..).unwrap_or(&[]);
    let out = sys.stdout();
    let mut run = Run { sys, name, out, buffer: Vec::new(), write_failed: false };
    let status = match name {
        "base64" => digest::base64(&mut run, rest),
        "md5sum" => digest::sum(&mut run, rest, digest::Kind::Md5),
        "sha256sum" => digest::sum(&mut run, rest, digest::Kind::Sha256),
        "cmp" => files::cmp(&mut run, rest),
        "mktemp" => files::mktemp(&mut run, rest),
        "realpath" => files::realpath(&mut run, rest),
        "readlink" => files::readlink(&mut run, rest),
        "diff" => diff::diff(&mut run, rest),
        "patch" => patch::patch(&mut run, rest),
        "expr" => expr::expr(&mut run, rest),
        "pgrep" => procs::pgrep(&mut run, rest, false),
        "pkill" => procs::pgrep(&mut run, rest, true),
        "killall" => procs::killall(&mut run, rest),
        "nproc" => procs::nproc(&mut run, rest),
        "sed" => sed::sed(&mut run, rest),
        "find" => find::find(&mut run, rest),
        "grep" => grep::grep(&mut run, rest),
        "less" => pager::pager(&mut run, rest, false),
        "more" => pager::pager(&mut run, rest, true),
        "comm" => text::comm(&mut run, rest),
        "nl" => text::nl(&mut run, rest),
        "od" => text::od(&mut run, rest),
        "paste" => text::paste(&mut run, rest),
        "rev" => text::rev(&mut run, rest),
        "split" => text::split(&mut run, rest),
        "tac" => text::tac(&mut run, rest),
        _ => {
            run.warn("unknown command");
            127
        }
    };
    run.flush();
    if run.write_failed && status == 0 {
        1
    } else {
        status
    }
}
