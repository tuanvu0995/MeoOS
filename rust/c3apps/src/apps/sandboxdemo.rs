//! Sandbox Demo: shows what the permission sandbox does to an app, and is the probe of the sandbox tests.
//!
//! It ships in the system image, where it is a system app and nothing is refused. Installed as a copy
//! (`sandbox install sandboxdemo demo "Sandbox Demo"`, then run `demo`) it is an ordinary sandboxed app.
//! Its manifest (src/bin/sandboxdemo.rs) declares Documents, Downloads, All files, Clipboard, Open other apps,
//! System settings and Network, and on purpose not Desktop: that one is refused without a prompt.
//!
//! With arguments it runs one operation without a window and exits with 0 (worked) or 1 (refused):
//! `demo read|write|list|stat <path>`, `demo move|link <from> <to>`, `demo show <path>` (print the file), `demo jit anon-wx|anon-rx|memfd|file <path>|own <path>` (ask the kernel for
//! executable memory; tools/sandbox-qemu-test.py), `demo status|request <permission>`, `demo clip`, `demo launch <command>`,
//! `demo restrict <file>` (open the file, `sandbox::restrict_player`, then read it; the result goes to the system
//! log, for the call closes the terminal), `demo ask <permission>` (opens a window and raises the first-use prompt at once), `demo windows` (what the
//! display server lets it do with windows),
//! `demo net <udp|tcp|listen|accept|raw|local> [port]`,
//! `demo set <setting>`, `demo setstr <setting> <text>`, `demo get <setting>`, `demo resetsettings`,
//! `demo notify <title>`, `demo alarm <seconds> <key>`, `demo alarms` (the keys of its own alarms),
//! `demo alarm-ask <seconds> <key>` (`alarm` from a window, which raises the first-use question), `demo muted <app>`, `demo log <lines>`, `demo kill <pid>`,
//! `demo query <app id> <permission>` (another app's standing: system apps only), `demo whoami`, and for the
//! Trash tests (tools/trash-qemu-test.py) `demo trash <path>`, `demo trash-list`,
//! `demo trash-restore <stored name>`, `demo trash-empty`, `demo hold <path>` (append "one", keep the file open
//! for four seconds, append "two", close) and `demo fill <folder>` (write files until the disk is full).
use meokit::alarm;
use meokit::fs;
use meokit::gfx::Color;
use meokit::notify;
use meokit::println;
use meokit::sandbox::{self, Permission, Status};
use meokit::settings;
use meokit::sys;
use crate::trash::{self, KernelFs, Trash};
use meokit::ui;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

extern "C" {
    fn kprintf(fmt: *const core::ffi::c_char, ...);
}

/// One line to the system log (the C library sends it with C3_log).
fn log_line(text: &str) {
    let mut z = alloc::vec::Vec::from(text.as_bytes());
    z.push(0);
    unsafe { kprintf(b"%s\n\0".as_ptr() as *const core::ffi::c_char, z.as_ptr()) }
}

fn outcome<T>(r: fs::Result<T>, what: impl FnOnce(T) -> String) -> (String, bool) {
    match r {
        Ok(v) => (what(v), true),
        Err(e) => (e.message(), false),
    }
}

fn word(s: Status) -> &'static str {
    match s {
        Status::Allowed => "allowed",
        Status::Denied => "denied",
        Status::NotAsked => "ask",
    }
}

fn by_key(key: &str) -> Option<Permission> {
    Permission::ALL.iter().copied().find(|p| p.key() == key)
}

/// The Trash operations of the tests. Listing, restoring and emptying read the trash folders, which only a
/// system app can: a sandboxed copy sees an empty trash.
fn trash_command(op: &str, arg: &str) -> (String, bool) {
    let all = Trash::new(KernelFs, &sandbox::home_dir(), sys::uid());
    let done = match op {
        "trash" => trash::trash(arg).map(|_| String::from("trashed")),
        "trash-restore" => match all.list().iter().find(|i| i.stored == arg) {
            Some(item) => all.restore(item).map(|path| format!("restored to {}", path)),
            None => Err(trash::TrashError::NotFound),
        },
        "trash-empty" => all.empty().map(|n| format!("{} deleted", n)),
        _ => {
            let mut text = format!("{} bytes", all.total_size());
            for i in all.list() {
                let from = i.original.as_deref().unwrap_or("?");
                text.push_str(&format!("\n{} from={} dir={} dated={}", i.stored, from, i.is_dir, i.deleted.is_some()));
            }
            Ok(text)
        }
    };
    match done {
        Ok(text) => (text, true),
        Err(e) => (format!("{:?}", e), false),
    }
}

/// Fill the disk: files of 64 KB in `dir` until one cannot be written, then of 4 KB, then of 512 bytes (too
/// large to be stored inside a directory entry, so each needs a block), so that not a block is left.
fn fill(dir: &str) -> (String, bool) {
    let chunk = alloc::vec![0x55u8; 64 * 1024];
    let mut files = 0;
    for data in [&chunk[..], &chunk[..4096], &chunk[..512]] {
        while files < 4000 && fs::write(&fs::join(dir, &format!("fill-{}", files)), data).is_ok() {
            files += 1;
        }
        // the file that failed may exist with part of its content: it stays, it is what filled the disk
        files += 1;
    }
    (format!("disk full after {} files", files), true)
}

/// What the display server lets this program do with windows: windows that could pass for the system's, the
/// trusted mark, and whether a new window takes the keyboard from the marked one. Needs a display; the windows
/// go when the process ends.
fn window_rights() -> (String, bool) {
    use meokit::sys::win::{Wait, Window, EV_FOCUS};
    use meokit::win;
    let flagged = |flags| win::create(&win::Opts { title: "probe", pos: None, size: (160, 100), flags }).is_some();
    let lost_focus = |w: &Window| {
        let mut lost = false;
        while let Wait::Event(e) = w.wait(200) {
            lost |= e.kind == EV_FOCUS && e.down == 0;
        }
        lost
    };
    let (frameless, nochip) = (flagged(win::FRAMELESS), flagged(win::NO_CHIP));
    let first = match Window::create("probe A", 160, 100) {
        Some(w) => w,
        None => return (String::from("no window"), false),
    };
    let trusted = win::trust(first.id());
    lost_focus(&first); // empties the queue
    let second = Window::create("probe B", 160, 100);
    let kept = second.is_some() && !lost_focus(&first);
    let text = format!("frameless={} nochip={} trusted={} kept={}", frameless, nochip, trusted, kept);
    (text, frameless && nochip && trusted && kept)
}

// A system call by the kernel's number (user/lib/start.c), for what the toolkit has no function for
extern "C" {
    fn c3_raw(nr: core::ffi::c_long, a: core::ffi::c_long, b: core::ffi::c_long, c: core::ffi::c_long,
              d: core::ffi::c_long, e: core::ffi::c_long, f: core::ffi::c_long) -> core::ffi::c_long;
}

/// One socket operation, as the permissions see it: `udp <port>` binds a datagram socket, `tcp <port>` a stream
/// socket, `listen <port>` goes on to listen, `accept` calls accept on a socket that does not listen, `raw`
/// opens a raw socket, `local` a pair of local sockets.
fn net_command(op: &str, port: u16) -> (String, bool) {
    use core::ffi::c_long;
    const EACCES: c_long = 13;
    // The raw system call: the result, or a negative errno
    let call = |nr: c_long, a: c_long, b: c_long, c: c_long, d: c_long| -> c_long {
        // SAFETY: the calls made here take numbers and addresses of memory that lives as long as the call
        unsafe { c3_raw(nr, a, b, c, d, 0, 0) }
    };
    // the kernel's numbers
    const SOCKET: c_long = 198;
    const SOCKETPAIR: c_long = 199;
    const BIND: c_long = 200;
    const LISTEN: c_long = 201;
    const ACCEPT: c_long = 202;
    // struct sockaddr_in: family AF_INET, then the port in network byte order, any address
    let mut addr = [0u8; 16];
    addr[0] = 2;
    addr[2..4].copy_from_slice(&port.to_be_bytes());
    let addr = addr.as_ptr() as c_long;
    let result = if op == "local" {
        let mut pair = [0i32; 2];
        call(SOCKETPAIR, 1, 1, 0, pair.as_mut_ptr() as c_long) // AF_UNIX, a stream
    } else {
        // AF_INET: a datagram socket, a raw one for ICMP, or else a stream
        let (kind, protocol) = match op {
            "udp" => (2, 0),
            "raw" => (3, 1),
            _ => (1, 0),
        };
        match call(SOCKET, 2, kind, protocol, 0) {
            fd if fd < 0 || op == "raw" => fd,
            fd => match op {
                "accept" => call(ACCEPT, fd, 0, 0, 0),
                "listen" => match call(BIND, fd, addr, 16, 0) {
                    0 => call(LISTEN, fd, 1, 0, 0),
                    failed => failed,
                },
                _ => call(BIND, fd, addr, 16, 0),
            },
        }
    };
    match result {
        r if r >= 0 => (String::from("done"), true),
        r if r == -EACCES => (String::from("Permission denied"), false),
        r => (format!("errno {}", -r), false),
    }
}

/// The order `sandbox::restrict_player` asks for: open everything, restrict, and only then read the first byte.
/// The terminal is gone afterwards, so what happened goes to the system log and into the exit status.
fn restricted_read(path: &str) -> (String, bool) {
    let mut file = match fs::File::open(path, fs::Mode::Read) {
        Ok(f) => f,
        Err(e) => return (e.message(), false),
    };
    if let Err(errno) = sandbox::restrict_player() {
        return (format!("not restricted: errno {}", errno), false);
    }
    let mut buf = [0u8; 64];
    let read = file.read(&mut buf).unwrap_or(0);
    let closed = fs::read(path).is_err(); // the same file, by its path: no longer to be had
    let ok = read > 0 && closed;
    log_line(&format!("restricted: read {} bytes, opening again {}", read, if closed { "refused" } else { "WORKED" }));
    (String::new(), ok)
}

/// System calls by number, for what the toolkit has no function for: executable memory.
mod exec_memory {
    use alloc::format;
    use alloc::string::String;
    use meokit::fs;

    const OPENAT: usize = 56;
    const FTRUNCATE: usize = 46;
    const MMAP: usize = 222;
    const MPROTECT: usize = 226;
    const MEMFD_CREATE: usize = 279;
    const AT_FDCWD: usize = -100isize as usize;
    const PAGE: usize = 4096;
    const R: usize = 1;
    const W: usize = 2;
    const X: usize = 4;
    const SHARED: usize = 1;
    const PRIVATE: usize = 2;
    const ANONYMOUS: usize = 0x20;

    fn call(nr: usize, a: [usize; 6]) -> isize {
        let [a0, a1, a2, a3, a4, a5] = a.map(|v| v as core::ffi::c_long);
        // SAFETY: the calls made here take numbers and addresses of memory that lives as long as the call
        unsafe { super::c3_raw(nr as core::ffi::c_long, a0, a1, a2, a3, a4, a5) as isize }
    }

    fn said(r: isize) -> (String, bool) {
        if r < 0 && r > -4096 {
            (format!("refused {}", -r), false)
        } else {
            (String::from("executable"), true)
        }
    }

    fn map(prot: usize, flags: usize, fd: isize) -> isize {
        call(MMAP, [0, PAGE, prot, flags, fd as usize, 0])
    }

    fn map_file(path: &str) -> (String, bool) {
        let mut name = String::from(path);
        name.push('\0');
        let fd = call(OPENAT, [AT_FDCWD, name.as_ptr() as usize, 0, 0, 0, 0]);
        if fd < 0 {
            return (format!("cannot open {}", -fd), false);
        }
        said(map(R | X, PRIVATE, fd))
    }

    /// `demo jit <how> [path]`: may this process have executable memory of that kind?
    pub fn try_it(how: &str, path: &str) -> (String, bool) {
        match how {
            "anon-wx" => said(map(R | W | X, PRIVATE | ANONYMOUS, -1)),
            "anon-rx" => {
                let at = map(R | W, PRIVATE | ANONYMOUS, -1);
                if at < 0 {
                    return said(at);
                }
                said(call(MPROTECT, [at as usize, PAGE, R | X, 0, 0, 0]))
            }
            "memfd" => {
                let fd = call(MEMFD_CREATE, [b"jit\0".as_ptr() as usize, 0, 0, 0, 0, 0]);
                if fd < 0 || call(FTRUNCATE, [fd as usize, PAGE, 0, 0, 0, 0]) < 0 {
                    return (String::from("no memory file"), false);
                }
                said(map(R | X, SHARED, fd))
            }
            "file" => map_file(path),
            // the program writes the file itself first
            "own" => match fs::write(path, &[0u8; PAGE]) {
                Ok(()) => map_file(path),
                Err(e) => (e.message(), false),
            },
            _ => (String::from("usage: jit anon-wx|anon-rx|memfd|file <path>|own <path>"), false),
        }
    }
}

/// `demo talk <port>`: a UDP client on a connected socket, to the test's computer (10.0.2.2): send, then wait
/// for the answer (tests/cases/34_app_ports.py).
fn talk(port: u16) -> (String, bool) {
    extern "C" {
        fn c3_socket(kind: i32) -> i32;
        fn c3_connect(fd: i32, ip: u32, port: u16) -> i32;
        fn c3_send(fd: i32, data: *const u8, n: usize) -> i32;
        fn c3_recv(fd: i32, buf: *mut u8, n: usize) -> i32;
        fn c3_sock_timeout(fd: i32, ms: u32) -> i32;
    }
    let mut buf = [0u8; 16];
    let answered = unsafe {
        let fd = c3_socket(2);
        fd >= 0
            && c3_sock_timeout(fd, 3000) == 0
            && c3_connect(fd, u32::from_le_bytes([10, 0, 2, 2]), port) == 0
            && c3_send(fd, b"hello".as_ptr(), 5) == 5
            && c3_recv(fd, buf.as_mut_ptr(), buf.len()) == 5
    };
    (String::from(if answered { "answered" } else { "no answer" }), answered)
}

/// Renames or hard-links a file. The answer names the error number, which the tests compare.
fn both(from: &str, to: &str, link: bool) -> (String, bool) {
    extern "C" {
        fn vfs_rename(from: *const u8, to: *const u8) -> i32;
        fn vfs_link(from: *const u8, to: *const u8) -> i32;
    }
    let (from, to) = (format!("{}\0", from), format!("{}\0", to));
    let r = unsafe {
        if link {
            vfs_link(from.as_ptr(), to.as_ptr())
        } else {
            vfs_rename(from.as_ptr(), to.as_ptr())
        }
    };
    (format!("result {}", r), r == 0)
}

/// `demo stat <path>`: what statx() (without following a link) and access() for reading say about a path.
fn stat_command(path: &str) -> (String, bool) {
    const STATX: core::ffi::c_long = 291;
    const FACCESSAT: core::ffi::c_long = 48;
    const AT_FDCWD: core::ffi::c_long = -100;
    const AT_SYMLINK_NOFOLLOW: core::ffi::c_long = 0x100;
    const R_OK: core::ffi::c_long = 4;
    let name = format!("{}\0", path);
    let mut x = [0u64; 32];                      // struct statx
    // SAFETY: the calls take the terminated path and a buffer of struct statx's size, both alive
    let (stat, access) = unsafe {
        let name = name.as_ptr() as core::ffi::c_long;
        (c3_raw(STATX, AT_FDCWD, name, AT_SYMLINK_NOFOLLOW, 0x7ff, x.as_mut_ptr() as core::ffi::c_long, 0),
         c3_raw(FACCESSAT, AT_FDCWD, name, R_OK, 0, 0, 0))
    };
    if stat != 0 {
        return (format!("stat {} access {}", stat, access), false);
    }
    let dir = (x[3] >> 32) as u32 & 0o170000 == 0o040000;    // stx_mode, at byte 28
    (format!("stat 0 access {} dir={} nlink={} size={} mtime={}", access, dir, x[2] as u32, x[5], x[14]), true)
}

/// One operation for the tests: prints what happened, returns whether it worked.
fn command(args: &[String]) -> (String, bool) {
    let arg = args.get(2).map(|s| s.as_str()).unwrap_or("");
    match args[1].as_str() {
        "jit" => exec_memory::try_it(arg, args.get(3).map(|s| s.as_str()).unwrap_or("")),
        "read" => outcome(fs::read(arg), |v| format!("read {} bytes", v.len())),
        "show" => outcome(fs::read(arg), |v| String::from_utf8_lossy(&v).into_owned()),
        "write" => outcome(fs::write(arg, b"demo\n"), |_| String::from("written")),
        "stat" => stat_command(arg),
        "move" => both(arg, args.get(3).map(|s| s.as_str()).unwrap_or(""), false),
        "link" => both(arg, args.get(3).map(|s| s.as_str()).unwrap_or(""), true),
        "list" => outcome(fs::read_dir(arg), |v| format!("{} entries", v.len())),
        "fill" => fill(arg),
        "windows" => window_rights(),
        "hold" => outcome(fs::append_held(arg, b"one\n", 4000, b"two\n"), |_| String::from("held and closed")),
        op if op.starts_with("trash") => trash_command(op, arg),
        "status" => match by_key(arg) {
            Some(p) => (String::from(word(sandbox::status(p))), sandbox::status(p) == Status::Allowed),
            None => (String::from("no such permission"), false),
        },
        "request" => match by_key(arg) {
            Some(p) if sandbox::request(p) => (String::from("allowed"), true),
            _ => (String::from("denied"), false),
        },
        "restrict" => restricted_read(arg),
        "net" => net_command(arg, args.get(3).and_then(|s| s.parse().ok()).unwrap_or(0)),
        "talk" => talk(arg.parse().unwrap_or(0)),
        "clip" => {
            let ok = sandbox::request(Permission::Clipboard);
            (if ok { format!("{} bytes on the clipboard", sys::clipboard_get().len()) } else { String::from("Permission denied") }, ok)
        }
        "launch" => {
            let ok = sys::launch(&args[2..].join(" "));
            (String::from(if ok { "started" } else { "Permission denied" }), ok)
        }
        "spawn" => match meokit::process::Command::new("counter").spawn() {
            Ok(_) => (String::from("started"), true),
            Err(e) => (String::from(if e.errno() == 1 { "Permission denied" } else { "failed" }), false),
        },
        "set" => {
            let ok = settings::set_bool(arg, !settings::get_bool(arg, false));
            (String::from(if ok { "changed" } else { "Permission denied" }), ok)
        }
        "kill" => {
            let ok = sys::kill_task(arg.parse().unwrap_or(-1));
            (String::from(if ok { "ended" } else { "Permission denied" }), ok)
        }
        "query" => match by_key(args.get(3).map(|s| s.as_str()).unwrap_or("")) {
            Some(p) => (String::from(word(sandbox::query(arg, p))), sandbox::query(arg, p) == Status::Allowed),
            None => (String::from("no such permission"), false),
        },
        "setstr" => {
            let ok = settings::set_string(arg, args.get(3).map(|s| s.as_str()).unwrap_or(""));
            (String::from(if ok { "changed" } else { "Permission denied" }), ok)
        }
        "get" => (format!("{}", settings::get_int(arg, -1)), true),
        "resetsettings" => {
            settings::reset();
            (String::from("asked"), true)
        }
        "notify" => {
            let ok = notify::notify(arg, "from the sandbox demo").is_ok();
            (String::from(if ok { "posted" } else { "refused" }), ok)
        }
        "alarm" => set_alarm(arg, args.get(3).map(|s| s.as_str()).unwrap_or("")),
        "alarms" => match alarm::list() {
            Ok(all) => (all.iter().map(|a| a.alarm.key.as_str()).collect::<Vec<_>>().join(" "), true),
            Err(_) => (String::from("failed"), false),
        },
        "muted" => {
            // "app:<id>" is an installed app, any other name a poster of the system (docs/ui/notifications.md, "Identity")
            let (name, system) = match arg.strip_prefix("app:") {
                Some(id) => (id, false),
                None => (arg, true),
            };
            let m = notify::is_muted(&notify::Poster { name: String::from(name), system });
            (String::from(if m { "muted" } else { "not muted (or not for this app to know)" }), m)
        }
        "log" => {
            // n lines at once, then one more after a pause: shows the prefix and the rate limit of the system log
            let n: u32 = arg.parse().unwrap_or(1);
            for i in 0..n {
                log_line(&format!("burst {}", i));
            }
            if n > 32 {
                sys::sleep_ms(1500);
                log_line("after the pause");
            }
            (format!("{} lines", n), true)
        }
        "whoami" => {
            let own = sandbox::data_dir();
            (format!("sandboxed={} home={} own={}", sandbox::is_sandboxed(), sandbox::home_dir(), own.as_deref().unwrap_or("-")), true)
        }
        _ => (String::from("usage: read|show|write|list|stat <path> | status|request <permission> | clip | launch <command> | set <setting> | kill <pid> | query <app> <permission> | whoami"), false),
    }
}

/// A one-time alarm whose title is its key.
fn set_alarm(seconds: &str, key: &str) -> (String, bool) {
    let kind = alarm::Kind::Relative { seconds: seconds.parse().unwrap_or(1) };
    match alarm::set(&alarm::Alarm::new(key, kind, key)) {
        Ok(()) => (String::from("set"), true),
        Err(_) => (String::from("failed"), false),
    }
}

/// `demo alarm-ask`: the alarm is set by a program with a window, so the system may ask the user.
fn alarm_with_window(seconds: &str, key: &str) -> ! {
    let mut frames = 0;
    let mut done = (String::new(), false);
    ui::run("Sandbox Demo", 320, 90, |ui| {
        ui.label("Setting an alarm");
        frames += 1;
        if frames == 2 {
            done = set_alarm(seconds, key);     // waits here while the prompt is on the screen
            ui.close();
        }
    });
    println!("{}", done.0);
    sys::exit(if done.1 { 0 } else { 1 })
}

/// `demo ask <permission>`: open a small window (only an app with a window may raise the prompt), ask for the
/// permission at once and report the answer. The way to raise a live prompt from a script.
fn ask_with_window(key: &str) -> ! {
    let p = match by_key(key) {
        Some(p) => p,
        None => {
            println!("no such permission");
            sys::exit(1)
        }
    };
    let mut frames = 0;
    let mut allowed = false;
    ui::run("Sandbox Demo", 320, 90, |ui| {
        ui.label(&format!("Asking for: {}", p.title()));
        frames += 1;
        if frames == 2 {
            allowed = sandbox::request(p);      // waits here while the prompt is on the screen
            ui.close();
        }
    });
    println!("{}", if allowed { "allowed" } else { "denied" });
    sys::exit(if allowed { 0 } else { 1 })
}

/// Listen, say so, take one connection and close the listening socket: what is left open is the connection
/// (`demo serve <port> once`).
fn accept_one(port: u16) -> bool {
    extern "C" {
        fn c3_socket(kind: i32) -> i32;
        fn c3_bind(fd: i32, ip: u32, port: u16) -> i32;
        fn c3_listen(fd: i32, backlog: i32) -> i32;
        fn c3_accept(fd: i32, ip: *mut u32, port: *mut u16) -> i32;
        fn c3_sock_close(fd: i32) -> i32;
    }
    unsafe {
        let fd = c3_socket(1);
        if fd < 0 || c3_bind(fd, 0, port) != 0 || c3_listen(fd, 1) != 0 {
            return false;
        }
        println!("serve {}: listening", port);
        let taken = c3_accept(fd, core::ptr::null_mut(), core::ptr::null_mut()) >= 0;
        c3_sock_close(fd);
        taken
    }
}

/// `demo serve <port>`: with a window, ask the firewall for a TCP port from the local network, listen on it and
/// stay until the window is closed (tests/cases/34_app_ports.py).
fn serve_with_window(port: u16, take_one: bool) -> ! {
    use meokit::net::{allow_inbound, NetError, Protocol, Scope};
    let mut frames = 0;
    let mut state = String::from("asking");
    ui::run("Sandbox Demo", 320, 90, |ui| {
        ui.label(&format!("Port {}: {}", port, state));
        frames += 1;
        if frames == 2 {
            // the call waits while the prompt is on the screen; the listening socket stays until the app ends
            state = match allow_inbound(port, Protocol::Tcp, Scope::Lan) {
                Ok(got) if take_one && accept_one(got) => format!("open {}", got),
                Ok(got) if !take_one && net_command("listen", got).1 => format!("open {}", got),
                Err(NetError::PortInUse) => String::from("in-use"),
                _ => String::from("refused"),
            };
            println!("serve {}: {}", port, state);
            ui.request_frame_in(100);
        }
    });
    sys::exit(0)
}

pub fn main(args: Vec<String>) {
    if args.len() > 2 && args[1] == "serve" {
        serve_with_window(args[2].parse().unwrap_or(0), args.len() > 3);
    }
    if args.len() > 2 && args[1] == "ask" {
        ask_with_window(&args[2]);
    }
    if args.len() > 3 && args[1] == "alarm-ask" {
        alarm_with_window(&args[2], &args[3]);
    }
    if args.len() > 1 {
        let (text, ok) = command(&args);
        println!("{}", text);
        sys::exit(if ok { 0 } else { 1 });
    }
    let home = sandbox::home_dir();
    let data = sandbox::data_dir();
    let mut lines: Vec<(String, String, bool)> = Vec::new();
    ui::run("Sandbox Demo", 520, 380, |ui| {
        ui.request_frame_in(500); // a permission prompt answers in a window of its own
        ui.muted(&match &data {
            Some(d) => format!("Sandboxed. Own folder: {}", d),
            None => String::from("Not sandboxed (system app): nothing is refused"),
        });
        let mut done: Option<(&str, (String, bool))> = None;
        ui.row(|ui| {
            if ui.button("Own folder") {
                let path = fs::join(data.as_deref().unwrap_or("/tmp"), "hello.txt");
                done = Some(("Write own folder", outcome(fs::write(&path, b"hello\n"), |_| format!("wrote {}", path))));
            }
            for (label, what, dir) in [("Documents", "List Documents", "Documents"), ("Downloads", "List Downloads", "Downloads"), ("Desktop", "List Desktop", "Desktop")] {
                if ui.button(label) {
                    let path = fs::join(&home, dir);
                    done = Some((what, outcome(fs::read_dir(&path), |v| format!("{} entries in {}", v.len(), path))));
                }
            }
        });
        ui.row(|ui| {
            if ui.button("Full disk") {
                done = Some(("List /home", outcome(fs::read_dir("/home"), |v| format!("{} entries", v.len()))));
            }
            if ui.button("Clipboard") {
                done = Some(("Read clipboard", command(&[String::new(), String::from("clip")])));
            }
            if ui.button("Open Files") {
                let ok = sys::launch("explorer");
                done = Some(("Launch Files", (String::from(if ok { "started" } else { "Permission denied" }), ok)));
            }
            if ui.button("Settings") {
                let ok = settings::set_bool("ui.dark", !settings::get_bool("ui.dark", false));
                done = Some(("Switch dark mode", (String::from(if ok { "changed" } else { "Permission denied" }), ok)));
            }
        });
        if let Some((what, (text, ok))) = done {
            lines.push((String::from(what), text, ok));
            if lines.len() > 4 {
                lines.remove(0);
            }
        }
        ui.separator();
        for group in [&[Permission::Documents, Permission::Downloads, Permission::Desktop][..], &[Permission::FullDisk, Permission::Clipboard][..], &[Permission::Launch, Permission::Settings][..]] {
            ui.row_h(20, |ui| {
                for p in group {
                    let (text, color): (&str, Color) = match sandbox::status(*p) {
                        Status::Allowed => ("allowed", ui::theme::green()),
                        Status::Denied => ("denied", ui::theme::danger()),
                        Status::NotAsked => ("will ask", ui::theme::text2()),
                    };
                    ui.colored(&format!("{}: {}", p.title(), text), color);
                }
            });
        }
        ui.separator();
        for (what, text, ok) in &lines {
            ui.colored(&format!("{}  →  {}", what, text), if *ok { ui::theme::green() } else { ui::theme::danger() });
        }
    });
}
