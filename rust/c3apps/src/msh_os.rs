//! MeoOS terminal, file and process operations for msh.
use alloc::collections::BTreeMap;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use core::ffi::{c_char, c_int, c_void, CStr};
use core::ptr;
use meokit::{fs, sys};
use msh::{
    editor::{Editor, Key},
    Output, RedirectKind, Stage, Sys,
};

#[repr(C)]
struct SpawnFd {
    parent: i32,
    child: i32,
}
#[repr(C)]
struct Spawn {
    program: *const c_char,
    argv: *const *const c_char,
    envp: *const *const c_char,
    fds: *const SpawnFd,
    cwd: *const c_char,
    label: *const c_char,
    fd_count: u32,
    mem_max_kb: u32,
    flags: u32,
    over_win: u32,
}

extern "C" {
    fn c3_spawn(req: *const Spawn) -> c_int;
    fn pipe2(fds: *mut c_int, flags: c_int) -> c_int;
    fn waitpid(pid: c_int, status: *mut c_int, options: c_int) -> c_int;
    fn proc_kill(pid: c_int) -> c_int;
    fn fd_nonblock(fd: c_int, on: bool) -> c_int;
    fn c3_raw(
        nr: core::ffi::c_long,
        a0: core::ffi::c_long,
        a1: core::ffi::c_long,
        a2: core::ffi::c_long,
        a3: core::ffi::c_long,
        a4: core::ffi::c_long,
        a5: core::ffi::c_long,
    ) -> core::ffi::c_long;
    fn c3_poll(fds: *mut PollFd, n: u32, timeout_ms: c_int) -> c_int;
    fn vfs_open(path: *const c_char, flags: c_int) -> c_int;
    fn vfs_close(fd: c_int) -> c_int;
    fn vfs_read(fd: c_int, buf: *mut c_void, n: u32) -> c_int;
    fn vfs_write(fd: c_int, buf: *const c_void, n: u32) -> c_int;
    fn vfs_create_private(path: *const c_char) -> c_int;
    fn getchar() -> c_int;
    fn key_pressed() -> bool;
    fn app_input_ended() -> bool;
    fn app_raw(on: bool);
    fn tty_open() -> c_int;
    fn tty_size(fd: c_int, rows: *mut c_int, cols: *mut c_int) -> c_int;
}

// MeoOS uses the Linux arm64 syscall numbers on both architectures.
const RT_SIGACTION: isize = 134;
const RT_SIGPROCMASK: isize = 135;
const PPOLL: isize = 73;
const SIGCHLD: usize = 17;
const CHILD_BIT: u64 = 1 << (SIGCHLD - 1);

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct SigAction {
    handler: usize,
    flags: usize,
    restorer: usize,
    mask: u64,
}

#[repr(C)]
struct PollFd {
    fd: i32,
    events: i16,
    revents: i16,
}

extern "C" fn child_changed(_: c_int) {}

/// Block SIGCHLD except during ppoll, so a child ending between waitpid and ppoll cannot be missed.
struct ChildEvents {
    old_mask: u64,
    old_action: SigAction,
}

impl ChildEvents {
    fn new() -> Option<Self> {
        let mut old_mask = 0u64;
        let mut old_action = SigAction::default();
        let bit = CHILD_BIT;
        let action = SigAction {
            handler: child_changed as *const () as usize,
            ..SigAction::default()
        };
        unsafe {
            if c3_raw(
                RT_SIGPROCMASK as _,
                0,
                &bit as *const _ as _,
                &mut old_mask as *mut _ as _,
                8,
                0,
                0,
            ) < 0
            {
                return None;
            }
            if c3_raw(
                RT_SIGACTION as _,
                SIGCHLD as _,
                &action as *const _ as _,
                &mut old_action as *mut _ as _,
                8,
                0,
                0,
            ) < 0
            {
                c3_raw(RT_SIGPROCMASK as _, 2, &old_mask as *const _ as _, 0, 8, 0, 0);
                return None;
            }
        }
        Some(Self { old_mask, old_action })
    }

    fn wait(&self, fds: &mut [PollFd]) -> bool {
        let mask = self.old_mask & !CHILD_BIT;
        unsafe {
            let result = c3_raw(
                PPOLL as _,
                fds.as_mut_ptr() as _,
                fds.len() as _,
                0,
                &mask as *const _ as _,
                8,
                0,
            );
            result >= 0 || result == -4
        }
    }
}

impl Drop for ChildEvents {
    fn drop(&mut self) {
        unsafe {
            c3_raw(
                RT_SIGACTION as _,
                SIGCHLD as _,
                &self.old_action as *const _ as _,
                0,
                8,
                0,
                0,
            );
            c3_raw(RT_SIGPROCMASK as _, 2, &self.old_mask as *const _ as _, 0, 8, 0, 0);
        }
    }
}

fn cstr(s: &str) -> Vec<u8> {
    let mut b = Vec::from(s.as_bytes());
    b.push(0);
    b
}

struct Fd(i32);
impl Drop for Fd {
    fn drop(&mut self) {
        if self.0 >= 0 {
            unsafe {
                vfs_close(self.0);
            }
        }
    }
}

fn pipe(fds: &mut Vec<Fd>) -> Option<(i32, i32)> {
    let mut p = [-1; 2];
    if unsafe { pipe2(p.as_mut_ptr(), 0) } < 0 {
        return None;
    }
    fds.push(Fd(p[0]));
    fds.push(Fd(p[1]));
    Some((p[0], p[1]))
}

fn open(fds: &mut Vec<Fd>, path: &str, flags: i32) -> Option<i32> {
    if path.contains('\0') {
        return None;
    }
    let fd = unsafe { vfs_open(cstr(path).as_ptr() as *const c_char, flags) };
    if fd < 0 {
        return None;
    }
    fds.push(Fd(fd));
    Some(fd)
}

fn resolve(name: &str, env: &BTreeMap<String, String>) -> Option<String> {
    let executable = |p: &str| fs::followed_metadata(p).is_ok_and(|m| !m.is_dir && !m.is_device && m.mode & 0o111 != 0);
    if name.contains('/') {
        return executable(name).then(|| name.to_string());
    }
    for dir in env.get("PATH").map_or("/system/apps", String::as_str).split(':') {
        let path = if dir.is_empty() {
            name.to_string()
        } else {
            format!("{dir}/{name}")
        };
        if executable(&path) {
            return Some(path);
        }
        if dir == "/system/apps" && sys::app_exists(name) {
            return Some(name.to_string());
        }
    }
    None
}

fn spawn(path: &str, args: &[String], env: &BTreeMap<String, String>, streams: [i32; 3]) -> i32 {
    if path.contains('\0') || args.iter().any(|a| a.contains('\0')) {
        return -1;
    }
    let path = cstr(path);
    let args: Vec<_> = args.iter().map(|s| cstr(s)).collect();
    let env: Vec<_> = env.iter().map(|(k, v)| cstr(&format!("{k}={v}"))).collect();
    let pointers = |v: &[Vec<u8>]| -> Vec<*const c_char> {
        v.iter()
            .map(|s| s.as_ptr() as *const c_char)
            .chain([ptr::null()])
            .collect()
    };
    let (argv, envp) = (pointers(&args), pointers(&env));
    let fds: Vec<_> = streams
        .into_iter()
        .enumerate()
        .filter(|(_, fd)| *fd >= 0)
        .map(|(child, parent)| SpawnFd {
            parent,
            child: child as i32,
        })
        .collect();
    let req = Spawn {
        program: path.as_ptr() as _,
        argv: argv.as_ptr(),
        envp: envp.as_ptr(),
        fds: fds.as_ptr(),
        cwd: ptr::null(),
        label: ptr::null(),
        fd_count: fds.len() as u32,
        mem_max_kb: 0,
        flags: 0,
        over_win: 0,
    };
    unsafe { c3_spawn(&req) }
}

struct System {
    interactive: bool,
}

impl System {
    fn run_pipeline(&mut self, stages: &[Stage], _env: &BTreeMap<String, String>, capture: bool) -> Output {
        let fail = || Output {
            status: 1,
            stdout: String::new(),
        };
        if stages.is_empty() {
            return fail();
        }
        let child_events = ChildEvents::new();
        let mut fds = Vec::new();
        let mut links = Vec::new();
        for _ in 1..stages.len() {
            let Some(p) = pipe(&mut fds) else {
                return fail();
            };
            links.push(p);
        }
        let input = if self.interactive && !capture {
            let Some(p) = pipe(&mut fds) else {
                return fail();
            };
            Some(p)
        } else {
            None
        };
        let output = if capture {
            let Some(p) = pipe(&mut fds) else {
                return fail();
            };
            Some(p)
        } else {
            None
        };
        let mut children = Vec::new();
        for (i, stage) in stages.iter().enumerate() {
            let Some(name) = stage.args.first() else {
                return fail();
            };
            let builtin = matches!(
                name.as_str(),
                "cd" | "pwd" | "exit" | "export" | "unset" | "history" | "echo" | "test" | "[" | "true" | "false"
            );
            let (path, args) = if name == "history" {
                (
                    String::from("/system/apps/msh"),
                    alloc::vec!["msh".into(), "--history".into()],
                )
            } else if builtin {
                let words = stage
                    .args
                    .iter()
                    .map(|a| format!("'{}'", a.replace('\'', "'\\''")))
                    .collect::<Vec<_>>()
                    .join(" ");
                (
                    String::from("/system/apps/msh"),
                    alloc::vec!["msh".into(), "-c".into(), words],
                )
            } else {
                (resolve(name, &stage.env).unwrap_or_default(), stage.args.clone())
            };
            if path.is_empty() {
                self.error(&format!("msh: {name}: command not found\n"));
                for &pid in &children {
                    unsafe {
                        proc_kill(pid);
                        waitpid(pid, &mut 0, 0);
                    }
                }
                return Output {
                    status: 127,
                    stdout: String::new(),
                };
            }
            let mut streams = [
                if i > 0 {
                    links[i - 1].0
                } else {
                    input.map_or(if capture { -1 } else { 0 }, |p| p.0)
                },
                if i + 1 < stages.len() {
                    links[i].1
                } else {
                    output.map_or(1, |p| p.1)
                },
                2,
            ];
            for r in &stage.redirects {
                let (slot, flags) = match r.kind {
                    RedirectKind::Input => (0, 1),
                    RedirectKind::Output => (1, 2 | 4 | 8),
                    RedirectKind::Append => (1, 2 | 4 | 16),
                    RedirectKind::Error => (2, 2 | 4 | 8),
                    RedirectKind::ErrorAppend => (2, 2 | 4 | 16),
                    RedirectKind::ErrorToOutput => {
                        streams[2] = streams[1];
                        continue;
                    }
                    RedirectKind::OutputToError => {
                        streams[1] = streams[2];
                        continue;
                    }
                };
                let Some(fd) = open(&mut fds, &r.target, flags) else {
                    self.error(&format!("msh: {}: cannot open\n", r.target));
                    for &pid in &children {
                        unsafe {
                            proc_kill(pid);
                            waitpid(pid, &mut 0, 0);
                        }
                    }
                    return fail();
                };
                streams[slot] = fd;
            }
            let pid = spawn(&path, &args, &stage.env, streams);
            if pid < 0 {
                self.error(&format!("msh: {name}: cannot start ({pid})\n"));
                for &pid in &children {
                    unsafe {
                        proc_kill(pid);
                        waitpid(pid, &mut 0, 0);
                    }
                }
                return fail();
            }
            children.push(pid);
        }
        let mut keep_in = input.map(|p| p.1);
        let keep_out = output.map(|p| p.0);
        fds.retain(|fd| Some(fd.0) == keep_in || Some(fd.0) == keep_out);
        if let Some(fd) = keep_in {
            unsafe {
                fd_nonblock(fd, true);
            }
        }
        if let Some(fd) = keep_out {
            unsafe {
                fd_nonblock(fd, true);
            }
        }
        let mut input_open = input.is_some();
        let mut pending = Vec::new();
        let mut data = Vec::new();
        let mut statuses = alloc::vec![None; children.len()];
        let mut interrupted = false;
        let mut eof = output.is_none();
        if input.is_some() {
            unsafe {
                app_raw(true);
            }
        }
        while statuses.iter().any(Option::is_none) || !eof {
            if input_open {
                while unsafe { key_pressed() } {
                    let ch = unsafe { getchar() };
                    if ch < 0 || ch == 3 {
                        interrupted = true;
                        break;
                    }
                    if ch == 4 {
                        input_open = false;
                        break;
                    }
                    pending.push(ch as u8);
                }
                if unsafe { app_input_ended() } {
                    interrupted = true;
                }
            }
            if let Some(fd) = keep_in {
                if !pending.is_empty() {
                    let n = unsafe { vfs_write(fd, pending.as_ptr() as _, pending.len() as u32) };
                    if n > 0 {
                        pending.drain(..n as usize);
                    } else if n < 0 && n != -11 {
                        pending.clear();
                        input_open = false;
                        keep_in = None;
                        fds.retain(|entry| entry.0 != fd);
                    }
                }
            }
            if !input_open && pending.is_empty() {
                if let Some(fd) = keep_in.take() {
                    fds.retain(|entry| entry.0 != fd);
                }
            }
            if interrupted {
                for (&pid, status) in children.iter().zip(&statuses) {
                    if status.is_none() {
                        unsafe {
                            proc_kill(pid);
                        }
                    }
                }
            }
            if let Some(fd) = keep_out {
                if !eof {
                    let mut buf = [0u8; 4096];
                    let n = unsafe { vfs_read(fd, buf.as_mut_ptr() as _, buf.len() as u32) };
                    if n == 0 || (n < 0 && n != -11) {
                        eof = true;
                    } else if n > 0 {
                        data.extend_from_slice(&buf[..n as usize]);
                    }
                }
            }
            for (&pid, status) in children.iter().zip(&mut statuses) {
                if status.is_none() {
                    let mut raw = 0;
                    let r = unsafe { waitpid(pid, &mut raw, 1) };
                    if r != 0 {
                        *status = Some(if r < 0 {
                            1
                        } else if raw & 0x7f == 0 {
                            (raw >> 8) & 255
                        } else {
                            128 + (raw & 0x7f)
                        });
                    }
                }
            }
            if statuses.iter().all(Option::is_some) && eof {
                break;
            }
            let mut ready = Vec::new();
            if input_open {
                ready.push(PollFd {
                    fd: 0,
                    events: 1,
                    revents: 0,
                });
            }
            if let Some(fd) = keep_in.filter(|_| !pending.is_empty()) {
                ready.push(PollFd {
                    fd,
                    events: 4,
                    revents: 0,
                });
            }
            if let Some(fd) = keep_out.filter(|_| !eof) {
                ready.push(PollFd {
                    fd,
                    events: 1,
                    revents: 0,
                });
            }
            // A timed fallback is needed only if signal setup failed.
            if !child_events.as_ref().is_some_and(|events| events.wait(&mut ready)) {
                unsafe {
                    c3_poll(ready.as_mut_ptr(), ready.len() as u32, 100);
                }
            }
        }
        if input.is_some() {
            unsafe {
                app_raw(false);
            }
        }
        Output {
            status: if interrupted {
                130
            } else {
                statuses.last().copied().flatten().unwrap_or(1)
            },
            stdout: String::from_utf8_lossy(&data).into_owned(),
        }
    }
}

impl Sys for System {
    fn cwd(&mut self) -> String {
        fs::current_dir().unwrap_or_else(|| "/".into())
    }
    fn chdir(&mut self, path: &str) -> bool {
        fs::change_dir(path).is_ok()
    }
    fn entries(&mut self, path: &str) -> Vec<(String, bool)> {
        fs::read_dir(path)
            .unwrap_or_default()
            .into_iter()
            .filter(|e| !e.name.chars().any(char::is_control))
            .map(|e| (e.name, e.is_dir))
            .collect()
    }
    fn exists(&mut self, path: &str) -> bool {
        fs::exists(path)
    }
    fn file_test(&mut self, path: &str, follow: bool) -> Option<(bool, bool, bool, u64)> {
        let m = if follow {
            fs::followed_metadata(path)
        } else {
            fs::metadata(path)
        }
        .ok()?;
        Some((!m.is_dir && !m.is_device && !m.is_link, m.is_dir, m.is_link, m.size))
    }
    fn executable(&mut self, path: &str) -> bool {
        fs::followed_metadata(path).is_ok_and(|m| !m.is_dir && !m.is_device && m.mode & 0o111 != 0)
    }
    fn pipeline(&mut self, stages: &[Stage], env: &BTreeMap<String, String>, capture: bool) -> Output {
        self.run_pipeline(stages, env, capture)
    }
    fn write_file(&mut self, path: &str, text: &str, append: bool) -> bool {
        fs::File::open(path, if append { fs::Mode::Append } else { fs::Mode::Write })
            .and_then(|mut f| f.write_all(text.as_bytes()))
            .is_ok()
    }
    fn write(&mut self, text: &str) {
        sys::print(text);
    }
    fn error(&mut self, text: &str) {
        sys::print(text);
    }
}

fn history_load(path: &str) -> Vec<String> {
    let Ok(f) = fs::File::open_no_follow(path, fs::Mode::Read) else {
        return Vec::new();
    };
    let Ok(meta) = f.metadata() else {
        return Vec::new();
    };
    if meta.uid as u32 != sys::uid() || meta.is_dir || meta.is_device {
        return Vec::new();
    }
    let _ = f.set_mode(0o600);
    let mut f = f;
    let skip = meta.size > 16384;
    if skip && f.seek(fs::Seek::Start(meta.size - 16384)).is_err() {
        return Vec::new();
    }
    let mut bytes = alloc::vec![0u8; 16384];
    let mut n = 0;
    while n < bytes.len() {
        match f.read(&mut bytes[n..]) {
            Ok(0) | Err(_) => break,
            Ok(got) => n += got,
        }
    }
    let bytes = &bytes[..n];
    let bytes = if skip {
        bytes
            .iter()
            .position(|&c| c == b'\n')
            .map_or(&bytes[..0], |i| &bytes[i + 1..])
    } else {
        bytes
    };
    let mut lines: Vec<String> = String::from_utf8_lossy(bytes)
        .lines()
        .filter(|s| !s.starts_with([' ', '\t']) && !s.chars().any(char::is_control))
        .map(String::from)
        .collect();
    msh::editor::bound_history(&mut lines);
    lines
}

fn history_append(path: &str, line: &str) {
    if path.contains('\0') {
        return;
    }
    let p = cstr(path);
    unsafe {
        vfs_create_private(p.as_ptr() as *const c_char);
    }
    let Ok(mut f) = fs::File::open_no_follow(path, fs::Mode::Append) else {
        return;
    };
    let Ok(meta) = f.metadata() else {
        return;
    };
    if meta.uid as u32 != sys::uid() || meta.is_dir || meta.is_device {
        return;
    }
    if f.set_mode(0o600).is_ok() {
        let _ = f.write_all(format!("{line}\n").as_bytes());
    }
    let trim = f.metadata().is_ok_and(|m| m.size > 16384);
    drop(f);
    if trim {
        let lines = history_load(path);
        if lines.is_empty() {
            return;
        }
        let tmp = format!("{path}.tmp");
        let name = cstr(&tmp);
        if unsafe { vfs_create_private(name.as_ptr() as _) } < 0 {
            return;
        }
        let ok = fs::File::open_no_follow(&tmp, fs::Mode::Write).is_ok_and(|mut out| {
            let text = lines.join("\n") + "\n";
            out.write_all(text.as_bytes()).is_ok() && out.sync().is_ok()
        });
        if !ok || fs::rename(&tmp, path).is_err() {
            let _ = fs::remove(&tmp);
        }
    }
}

fn width(c: char) -> usize {
    sys::char_columns(c as u32)
}

fn read_key() -> Option<Key> {
    let c = unsafe { getchar() };
    if c < 0 {
        return None;
    }
    match c as u8 {
        b'\r' | b'\n' => Some(Key::Enter),
        b'\t' => Some(Key::Tab),
        8 | 127 => Some(Key::Backspace),
        6 => Some(Key::Right),
        1..=26 => Some(Key::Ctrl((b'a' + c as u8 - 1) as char)),
        27 => {
            let b = unsafe { getchar() };
            if b != b'[' as i32 && b != b'O' as i32 {
                return Some(Key::Char('\0'));
            }
            let mut seq = Vec::new();
            loop {
                let n = unsafe { getchar() };
                if n < 0 {
                    return None;
                }
                seq.push(n as u8);
                if (0x40..=0x7e).contains(&(n as u8)) {
                    break;
                }
            }
            Some(match seq.as_slice() {
                b"A" => Key::Up,
                b"B" => Key::Down,
                b"C" => Key::Right,
                b"D" => Key::Left,
                b"H" | b"1~" | b"7~" => Key::Home,
                b"F" | b"4~" | b"8~" => Key::End,
                b"3~" => Key::Delete,
                b"1;5C" => Key::WordRight,
                b"1;5D" => Key::Left,
                _ => Key::Char('\0'),
            })
        }
        b if b < 128 => Some(Key::Char(b as char)),
        b => {
            let count = match b {
                0xc2..=0xdf => 2,
                0xe0..=0xef => 3,
                0xf0..=0xf4 => 4,
                _ => 0,
            };
            if count == 0 {
                return Some(Key::Char('\0'));
            }
            let mut bytes = alloc::vec![b];
            for _ in 1..count {
                let n = unsafe { getchar() };
                if !(0x80..=0xbf).contains(&n) {
                    return Some(Key::Char('\0'));
                }
                bytes.push(n as u8);
            }
            Some(
                core::str::from_utf8(&bytes)
                    .ok()
                    .and_then(|s| s.chars().next())
                    .map_or(Key::Char('\0'), Key::Char),
            )
        }
    }
}

/// Entry point. The argument vector is followed by the environment vector.
pub unsafe fn run(argc: c_int, argv: *const *const c_char) -> c_int {
    let args = sys::args(argc, argv);
    let mut env = BTreeMap::new();
    let mut p = argv.add(argc as usize + 1);
    while !p.is_null() && !(*p).is_null() {
        if let Ok(pair) = CStr::from_ptr(*p).to_str() {
            if let Some((key, value)) = pair.split_once('=') {
                env.insert(key.to_string(), value.to_string());
            }
        }
        p = p.add(1);
    }
    let mut shell = msh::Shell::new(env);
    let mut system = System { interactive: false };
    if args.get(1).is_some_and(|s| s == "--history") {
        let path = format!("{}/.msh_history", shell.variable("HOME"));
        for (i, line) in history_load(&path).iter().enumerate() {
            sys::print(&format!("{:>4}  {line}\n", i + 1));
        }
        return 0;
    }
    if args.get(1).is_some_and(|s| s == "-c") {
        return args.get(2).map_or(2, |s| shell.run(&mut system, s));
    }
    if args.len() > 1 {
        shell.set_arguments(&args[2..]);
        return match fs::read_to_string(&args[1]) {
            Ok(source) => shell.run(&mut system, &source),
            Err(_) => {
                sys::print("msh: cannot read script\n");
                1
            }
        };
    }
    let home = shell.variable("HOME").to_string();
    let history_path = format!("{home}/.msh_history");
    let mut editor = Editor::new(history_load(&history_path));
    let tty = tty_open();
    if tty < 0 {
        return 1;
    }
    system.interactive = true;
    let prompt = if sys::uid() == 0 { "msh# " } else { "msh$ " };
    let mut row = 0;
    let mut last_tab = false;
    unsafe {
        app_raw(true);
    }
    loop {
        let (mut rows, mut cols) = (24, 80);
        unsafe {
            tty_size(tty, &mut rows, &mut cols);
        }
        let columns = if cols > 0 { cols as usize } else { 80 };
        let colour = shell.variable("HIGHLIGHT") != "0";
        editor.set_suggestions(colour);
        let highlighted = colour.then(|| shell.highlight(&mut system, &editor.line));
        let (paint, new_row) = msh::render(&editor, prompt, columns, row, highlighted.as_deref(), width);
        sys::print(&paint);
        row = new_row;
        let Some(key) = read_key() else {
            break;
        };
        let repeated_tab = key == Key::Tab && last_tab;
        last_tab = key == Key::Tab;
        match key {
            Key::Ctrl('c') => {
                sys::print("^C\n");
                editor.key(key);
                row = 0;
            }
            Key::Ctrl('d') if editor.line.is_empty() => break,
            Key::Ctrl('l') => {
                sys::print("\x1b[2J\x1b[H");
                row = 0;
            }
            Key::Tab => {
                let names = shell.completions(&mut system, &editor.line, editor.cursor);
                if repeated_tab && names.len() > 1 {
                    sys::print(&format!("\n{}\n", names.join("  ")));
                    row = 0;
                } else {
                    editor.complete(&names);
                }
            }
            Key::Enter => {
                sys::print("\n");
                let record = !editor.line.is_empty()
                    && !editor.line.starts_with([' ', '\t'])
                    && editor.line.len() < 8192
                    && editor.history().last() != Some(&editor.line);
                let line = editor.accept();
                if record {
                    history_append(&history_path, &line);
                }
                shell.set_history(editor.history());
                unsafe {
                    app_raw(false);
                }
                shell.run(&mut system, &line);
                if shell.exiting {
                    break;
                }
                unsafe {
                    app_raw(true);
                }
                row = 0;
            }
            _ => editor.key(key),
        }
    }
    unsafe {
        app_raw(false);
        vfs_close(tty);
    }
    shell.status
}
