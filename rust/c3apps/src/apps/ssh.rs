//! ssh, ssh-keygen: the SSH client.
//!
//!   ssh [-p port] [-i keyfile] [-t|-T] [user@]host [command...]
//!   ssh-keygen [-f file]
//!
//! Without a command: a login session on a pty of the local window's size, keys passed through unchanged.
//! With a command: no pty, standard input passed through to its end, exit status of the command.
//! Host keys are checked against ~/.ssh/known_hosts; login is by key (~/.ssh/id_ed25519 or -i), then by
//! password. Design and limits: docs/network/ssh-client-design.md; use: docs/network/ssh.md.
//!
//! The protocol is the C library's (meokit::ssh). Everything this file needs from the system it asks
//! through the `Os` trait, so the same code runs as a process and on a development computer for the host
//! tests (tools/ssh-host/rust/).

use meokit::ssh::{self, Auth, HostState, KeyError, Secret, Session};
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use core::ffi::CStr;

const WINDOW: u32 = 256 * 1024; // output is written to the terminal as it arrives, so nothing is buffered here
const KNOWN_HOSTS_MAX: usize = 32768; // largest known_hosts file that is read
const IO_TIMEOUT_MS: u32 = 30000; // a send that makes no progress, an answer that does not come
const ALIVE_MS: u32 = 60000; // silence after which the other side is asked whether it is still there
const ALIVE_MAX: i32 = 3;
const EXIT_FAILED: i32 = 255; // connection or login failure, as OpenSSH reports it
pub const USAGE: i32 = -2; // a wrong command line: the caller prints the usage line
const USER_MAX: usize = 32;

pub struct User {
    pub name: String,
    pub home: String,
    pub uid: u32,
}

pub struct Stat {
    pub is_dir: bool,
    pub uid: u32,
    pub mode: u32, // permission bits
}

pub enum Key {
    Byte(u8),
    /// Nothing typed right now.
    None,
    /// The terminal is gone.
    Gone,
}

pub enum Input {
    Data(usize),
    /// Nothing right now.
    None,
    /// The input has ended.
    End,
}

pub enum ConnectError {
    Resolve,
    Connect,
}

/// What the client needs from the system it runs on.
pub trait Os {
    // terminal
    fn print(&mut self, text: &str);
    /// Bytes to the terminal, unchanged.
    fn write(&mut self, data: &[u8]);
    /// Can questions be asked (a terminal, not a background job)?
    fn interactive(&mut self) -> bool;
    /// One line typed at the terminal, without its line end. None: no terminal, or interrupted.
    fn read_line(&mut self, prompt: &str, echo: bool) -> Option<Secret>;
    /// On: every key arrives as typed, the interrupt key too. Must be off again when the program ends.
    fn raw(&mut self, on: bool);
    /// A key of a raw terminal, without waiting.
    fn key(&mut self) -> Key;
    /// Columns and rows of the terminal window.
    fn window_size(&mut self) -> (u32, u32);
    /// Standard input as a byte stream (a pipe, or the terminal line by line), without waiting.
    fn input(&mut self, buf: &mut [u8]) -> Input;
    // time, random numbers
    fn now_ms(&mut self) -> u32;
    fn sleep_ms(&mut self, ms: u32);
    /// From the system's secure generator; false if it cannot deliver (the buffer must then not be used).
    fn random(&mut self, buf: &mut [u8]) -> bool;
    // account and files
    fn user(&mut self) -> Option<User>;
    fn stat(&mut self, path: &str) -> Option<Stat>;
    fn read_file(&mut self, path: &str, max: usize) -> Option<Vec<u8>>;
    /// Create or replace; the file has `mode` before the first byte is in it.
    fn write_file(&mut self, path: &str, data: &[u8], mode: u32) -> bool;
    /// Append, creating the file with `mode` if there is none.
    fn append_file(&mut self, path: &str, data: &[u8], mode: u32) -> bool;
    fn make_dir(&mut self, path: &str, mode: u32) -> bool;
    fn remove(&mut self, path: &str);
    // network
    /// A connected TCP socket whose sends give up after `timeout_ms`; the number the SSH library uses.
    fn connect(&mut self, host: &str, port: u16, timeout_ms: u32) -> Result<i32, ConnectError>;
    fn close(&mut self, fd: i32);
    /// Our SSH identification line.
    fn version(&mut self) -> &'static CStr;
    /// New keys after this many bytes instead of the library's default; only the host tests set it.
    fn rekey_bytes(&mut self) -> Option<u32> {
        None
    }
}

struct Client<'a, O: Os> {
    os: &'a mut O,
    me: User,
    host: String,
    user: String,
    port: u16,
    dir: String,
    known_hosts: String,
    said_why: bool, // the host key check has already told the user why there is no connection
}

// ---- files that decide who is trusted ----
#[derive(PartialEq)]
enum FileState {
    Good,
    Missing,
    Unsafe,
}

impl<O: Os> Client<'_, O> {
    /// Only the user (or root) may be able to change the file; with `secret` nobody else may read it
    /// either, and it must be the user's own.
    fn file_state(&mut self, path: &str, dir: bool, secret: bool) -> FileState {
        let Some(st) = self.os.stat(path) else {
            return FileState::Missing;
        };
        let owner_ok = st.uid == self.me.uid || (!secret && st.uid == 0);
        if st.is_dir == dir && owner_ok && st.mode & (if secret { 0o077 } else { 0o022 }) == 0 {
            return FileState::Good;
        }
        self.os.print(&format!("ssh: {} has a bad owner or mode ({:o}): not used\n", path, st.mode));
        FileState::Unsafe
    }

    /// ~/.ssh, created on first use. False: it (or the home directory) could be changed by somebody else.
    fn ssh_dir(&mut self, create: bool) -> bool {
        let (home, dir) = (self.me.home.clone(), self.dir.clone());
        if self.file_state(&home, true, false) != FileState::Good {
            return false;
        }
        match self.file_state(&dir, true, false) {
            FileState::Good => true,
            FileState::Missing => create && self.os.make_dir(&dir, 0o700),
            FileState::Unsafe => false,
        }
    }

    // ---- host key ----
    fn host_key_ok(&mut self, pk: &[u8; 32]) -> bool {
        self.said_why = true;
        let fp = ssh::fingerprint(pk);
        let known = self.known_hosts.clone();
        let state = if self.ssh_dir(true) { self.file_state(&known, false, false) } else { FileState::Unsafe };
        if state == FileState::Unsafe {
            self.os.print(&format!("ssh: the list of known hosts cannot be trusted, stopping. Key offered by {}: {}\n", self.host, fp));
            return false;
        }
        let mut text = Vec::new();
        if state == FileState::Good {
            match self.os.read_file(&known, KNOWN_HOSTS_MAX) {
                Some(t) => text = t,
                None => {
                    self.os.print(&format!("ssh: cannot read {} (or it is larger than {} bytes), stopping\n", known, KNOWN_HOSTS_MAX));
                    return false;
                }
            }
        }
        match ssh::known_hosts_check(&text, &self.host, self.port, pk) {
            HostState::Match => return true,
            HostState::Changed => {
                self.os.print(&format!(
                    "\n@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@\n\
                     @    WARNING: REMOTE HOST IDENTIFICATION HAS CHANGED!     @\n\
                     @@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@\n\
                     The key of {host} is not the one stored for it.\n\
                     Someone may be intercepting this connection, or the host was set up again.\n\
                     Key offered now: {fp}\n\
                     If you know why it changed, remove the line for this host from\n{known}\n\
                     and connect again. Nothing was sent to the host.\n\n",
                    host = self.host
                ));
                return false;
            }
            HostState::Unknown => {}
        }

        self.os.print(&format!(
            "The host {} is not known yet.\ned25519 key fingerprint: {}\nCompare it with the fingerprint the host's owner gives you.\n",
            self.host, fp
        ));
        let answer = if self.os.interactive() { self.os.read_line("Trust this key and connect? Type yes or no: ", true) } else { None };
        if answer.map(|a| a.bytes() == b"yes") != Some(true) {
            self.os.print("Not connected.\n");
            return false;
        }
        // without the stored key a later change of the key could not be noticed: no storing, no connection
        let stored = match ssh::known_hosts_line(&self.host, self.port, pk) {
            Some(line) => self.os.append_file(&known, line.as_bytes(), 0o600),
            None => false,
        };
        if stored {
            self.os.print(&format!("Stored the key of {} in {}.\n", self.host, known));
        } else {
            self.os.print(&format!("ssh: cannot store the key in {}, not connecting\n", known));
        }
        stored
    }

    // ---- login ----
    fn login_with_key(&mut self, s: &mut Session, path: &str, named: bool) -> Auth {
        match self.file_state(path, false, true) {
            FileState::Missing => {
                if named {
                    self.os.print(&format!("ssh: no key file {}\n", path));
                }
                return Auth::Denied;
            }
            FileState::Unsafe => return Auth::Denied,
            FileState::Good => {}
        }
        let parsed = match self.os.read_file(path, ssh::PRIVKEY_MAX).map(Secret::new) {
            Some(text) => ssh::parse_private_key(text.bytes()),
            None => Err(KeyError::Bad),
        };
        match parsed {
            Ok((sk, pk)) => s.auth_key(&self.user, &sk, &pk),
            Err(e) => {
                self.os.print(&match e {
                    KeyError::Encrypted => format!("ssh: {} is protected by a passphrase, which is not supported: key not used\n", path),
                    KeyError::OtherType => format!("ssh: {} is not an ed25519 key: not used\n", path),
                    KeyError::Bad => format!("ssh: {} is not a usable private key file\n", path),
                });
                Auth::Denied
            }
        }
    }

    fn login_with_password(&mut self, s: &mut Session) -> Auth {
        let prompt = format!("{}@{}'s password: ", self.user, self.host);
        for _ in 0..3 {
            let Some(password) = self.os.read_line(&prompt, false) else {
                return Auth::Denied;
            };
            match s.auth_password(&self.user, &password) {
                Auth::Denied => self.os.print("Permission denied, please try again.\n"),
                other => return other,
            }
        }
        Auth::Denied
    }

    fn login(&mut self, s: &mut Session, keyfile: Option<&str>) -> bool {
        let methods = match s.auth_methods(&self.user) {
            Ok(m) => m,
            Err(a) => return a == Auth::Ok,
        };
        let offers = |name: &str| methods.split(',').any(|m| m == name);
        let mut r = Auth::Denied;
        if offers("publickey") {
            let path = keyfile.map(String::from).unwrap_or_else(|| format!("{}/id_ed25519", self.dir));
            if keyfile.is_some() || self.ssh_dir(false) {
                r = self.login_with_key(s, &path, keyfile.is_some());
            }
        }
        if r == Auth::Denied && offers("password") && self.os.interactive() {
            r = self.login_with_password(s);
        }
        if r == Auth::Denied {
            self.os.print(&format!("{}@{}: Permission denied ({}).\n", self.user, self.host, methods));
        }
        r == Auth::Ok
    }

    // ---- the session ----
    fn session(&mut self, s: &mut Session, command: Option<&str>, pty: bool) -> i32 {
        // `self.os` is borrowed by the output sink for the whole session; all other uses go through it
        let os = core::cell::RefCell::new(&mut *self.os);
        let mut sink = |data: &[u8], _err: bool| os.borrow_mut().write(data);
        let say = |text: &str| os.borrow_mut().print(text);

        if !s.open_channel(WINDOW, &mut sink) {
            say("ssh: the host refused to open a session\n");
            return EXIT_FAILED;
        }
        let (mut cols, mut rows) = (0, 0);
        if pty {
            (cols, rows) = os.borrow_mut().window_size();
            let mut req = Vec::new();
            ssh::put_string(&mut req, b"xterm-256color");
            put_size(&mut req, cols, rows);
            ssh::put_string(&mut req, &[0]); // terminal modes: only the end mark
            if !s.request(c"pty-req", true, &req, &mut sink) {
                say("ssh: the host gave no terminal; going on without one\n");
            }
        }
        let mut req = Vec::new();
        if let Some(c) = command {
            ssh::put_string(&mut req, c.as_bytes());
        }
        if !s.request(if command.is_some() { c"exec" } else { c"shell" }, true, &req, &mut sink) {
            say(if command.is_some() { "ssh: the host refused the command\n" } else { "ssh: the host refused the login session\n" });
            return EXIT_FAILED;
        }

        if pty {
            os.borrow_mut().raw(true); // the interrupt key belongs to the other side now
        }
        let mut buf = [0u8; ssh::CHAN_WRITE];
        let (mut held, mut escape, mut eof_sent, mut lost_tty) = (0usize, 1u8, false, false);
        let mut size_checked = os.borrow_mut().now_ms();
        'session: while s.channel_open() {
            let r = s.poll(false, &mut sink);
            if r < 0 {
                break;
            }
            let mut busy = r > 0;

            // input: never take more from the terminal than can be sent now
            let room = s.write_room();
            if held == 0 && room > 0 && !eof_sent {
                if pty {
                    // Keys go through unchanged, except "Enter ~ ." which ends a session whose other side
                    // no longer answers ("Enter ~ ~" sends one "~"). escape: 1 after Enter, 2 after Enter ~.
                    while held + 1 < room {
                        let ch = match os.borrow_mut().key() {
                            Key::Byte(b) => b,
                            Key::None => break,
                            Key::Gone => {
                                lost_tty = true;
                                break 'session;
                            }
                        };
                        if escape == 2 {
                            if ch == b'.' {
                                break 'session;
                            }
                            if ch != b'~' {
                                buf[held] = b'~';
                                held += 1;
                            }
                        } else if escape == 1 && ch == b'~' {
                            escape = 2;
                            continue;
                        }
                        escape = (ch == b'\r' || ch == b'\n') as u8;
                        buf[held] = ch;
                        held += 1;
                    }
                } else {
                    match os.borrow_mut().input(&mut buf[..room]) {
                        Input::Data(n) => held = n,
                        Input::None => {}
                        Input::End => {
                            eof_sent = true;
                            s.send_eof();
                        }
                    }
                }
            }
            if held > 0 {
                match s.write(&buf[..held]) {
                    None => break,
                    Some(0) => {}
                    Some(w) => {
                        buf.copy_within(w..held, 0);
                        held -= w;
                        busy = true;
                    }
                }
            }
            let now = os.borrow_mut().now_ms();
            if pty && now.wrapping_sub(size_checked) >= 500 && s.can_send() {
                size_checked = now;
                let (c, r) = os.borrow_mut().window_size();
                if (c, r) != (cols, rows) {
                    (cols, rows) = (c, r);
                    let mut req = Vec::new();
                    put_size(&mut req, cols, rows);
                    s.request(c"window-change", false, &req, &mut sink);
                }
            }
            if !s.alive(ALIVE_MS, ALIVE_MAX) {
                say(&format!("\r\nssh: {} does not answer any more\r\n", self.host));
                break;
            }
            if !busy {
                os.borrow_mut().sleep_ms(5);
            }
        }

        let ended = !s.channel_open(); // closed by both sides: the normal end
        if pty {
            let mut os = os.borrow_mut();
            os.raw(false);
            // whatever the other side left behind: attributes off, cursor on; after a broken connection also
            // leave the alternate screen and mouse reporting, which the program there could not undo any more
            os.write(if ended { b"\x1b[0m\x1b[?25h" } else { b"\x1b[0m\x1b[?25h\x1b[?1049l\x1b[?1000l\x1b[?1002l\x1b[?1006l" });
            if !lost_tty {
                os.print(&format!("\r\nConnection to {} closed.\r\n", self.host));
            }
        }
        match s.exit_status() {
            Some(status) if ended => status as i32,
            _ if command.is_some() || !ended => EXIT_FAILED,
            _ => 0,
        }
    }
}

fn put_size(out: &mut Vec<u8>, cols: u32, rows: u32) {
    ssh::put_u32(out, cols);
    ssh::put_u32(out, rows);
    ssh::put_u32(out, 0); // size in pixels: unknown
    ssh::put_u32(out, 0);
}

/// A host name goes into known_hosts and onto the screen: letters, digits, dot and dash only, in lower case.
fn clean_host(name: &str) -> Option<String> {
    let host = name.to_ascii_lowercase();
    let ok = !host.is_empty() && host.len() < 64 && host.bytes().all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'.' || b == b'-');
    ok.then_some(host)
}

fn account<O: Os>(os: &mut O, tool: &str) -> Option<(User, String)> {
    match os.user() {
        Some(me) => {
            let dir = format!("{}/.ssh", me.home);
            Some((me, dir))
        }
        None => {
            os.print(&format!("{}: no account for this user\n", tool));
            None
        }
    }
}

pub fn main<O: Os>(os: &mut O, args: &[String]) -> i32 {
    let (mut port, mut keyfile, mut want_pty) = (22u16, None, None);
    let mut i = 1;
    while i < args.len() && args[i].starts_with('-') {
        match (args[i].as_str(), args.get(i + 1)) {
            ("-p", Some(p)) => match p.parse::<u16>() {
                Ok(p) if p != 0 => port = p,
                _ => return USAGE,
            },
            ("-i", Some(f)) => keyfile = Some(f.as_str()),
            ("-t", _) => want_pty = Some(true),
            ("-T", _) => want_pty = Some(false),
            _ => return USAGE,
        }
        i += if matches!(args[i].as_str(), "-p" | "-i") { 2 } else { 1 };
    }
    let Some(target) = args.get(i) else {
        return USAGE;
    };
    let command = args[i + 1..].join(" ");
    if command.len() > 255 {
        os.print("ssh: command too long\n");
        return EXIT_FAILED;
    }
    let command = (!command.is_empty()).then_some(command.as_str());
    let pty = want_pty.unwrap_or(command.is_none());

    let Some((me, dir)) = account(os, "ssh") else {
        return EXIT_FAILED;
    };
    let (user, host) = match target.rsplit_once('@') {
        Some((u, h)) => (u.to_string(), h),
        None => (me.name.clone(), target.as_str()),
    };
    if user.is_empty() || user.len() >= USER_MAX {
        os.print("ssh: bad user name\n");
        return EXIT_FAILED;
    }
    let Some(host) = clean_host(host) else {
        os.print("ssh: bad host name\n");
        return EXIT_FAILED;
    };

    let fd = match os.connect(&host, port, IO_TIMEOUT_MS) {
        Ok(fd) => fd,
        Err(ConnectError::Resolve) => {
            os.print(&format!("ssh: cannot find the address of {}\n", host));
            return EXIT_FAILED;
        }
        Err(ConnectError::Connect) => {
            os.print(&format!("ssh: cannot connect to {} port {}\n", host, port));
            return EXIT_FAILED;
        }
    };
    let mut session = Session::new(fd, os.version(), IO_TIMEOUT_MS);
    if let Some(n) = os.rekey_bytes() {
        session.set_rekey_bytes(n);
    }
    let known_hosts = format!("{}/known_hosts", dir);
    let mut c = Client { os, me, host, user, port, dir, known_hosts, said_why: false };

    let mut code = EXIT_FAILED;
    if !session.handshake(&mut |pk| c.host_key_ok(pk)) {
        if !c.said_why {
            c.os.print(&format!(
                "ssh: no secure connection to {} (it needs curve25519-sha256, ssh-ed25519 and chacha20-poly1305, as OpenSSH 9.6 and later offer)\n",
                c.host
            ));
        }
    } else if c.login(&mut session, keyfile) {
        code = c.session(&mut session, command, pty);
        if !session.closed() {
            session.disconnect(11, c"bye");
        }
    } else if !session.closed() {
        session.disconnect(14, c"no more authentication methods");
    }
    drop(session); // erases the keys
    c.os.close(fd);
    code
}

// ---- ssh-keygen ----
pub fn keygen_main<O: Os>(os: &mut O, args: &[String]) -> i32 {
    let Some((me, dir)) = account(os, "ssh-keygen") else {
        return 1;
    };
    let path = match (args.len(), args.get(1).map(String::as_str)) {
        (1, _) => format!("{}/id_ed25519", dir),
        (3, Some("-f")) => args[2].clone(),
        _ => return USAGE,
    };
    let pub_path = format!("{}.pub", path);
    let comment = format!("{}@meoos", me.name);
    let mut c = Client { os, me, host: String::new(), user: String::new(), port: 0, dir, known_hosts: String::new(), said_why: false };
    if args.len() == 1 && !c.ssh_dir(true) {
        c.os.print(&format!("ssh-keygen: cannot use {}\n", c.dir));
        return 1;
    }
    let os = c.os;
    if os.stat(&path).is_some() {
        os.print(&format!("ssh-keygen: {} exists already; remove it first if you want a new key\n", path));
        return 1;
    }

    // the seed is the key: only from the system's secure generator, which may need a moment after boot
    let mut random = [0u8; 36];
    let mut seeded = false;
    for _ in 0..100 {
        if os.random(&mut random) {
            seeded = true;
            break;
        }
        os.sleep_ms(100);
    }
    if !seeded {
        os.print("ssh-keygen: the random number generator is not ready\n");
        return 1;
    }
    let check = [random[32], random[33], random[34], random[35]];
    let seed = Secret::new(random[..32].to_vec());
    ssh::wipe(&mut random);
    let Some((text, pk)) = ssh::new_private_key(&seed, &check, &comment) else {
        os.print("ssh-keygen: cannot make the key\n");
        return 1;
    };
    drop(seed);
    let line = format!("{} {}\n", ssh::public_key_line(&pk), comment);
    if !os.write_file(&path, text.bytes(), 0o600) || !os.write_file(&pub_path, line.as_bytes(), 0o644) {
        os.print("ssh-keygen: cannot write the key files\n");
        os.remove(&path);
        return 1;
    }
    os.print(&format!(
        "Private key: {} (keep it to yourself)\nPublic key:  {}\nFingerprint: {}\n{}",
        path,
        pub_path,
        ssh::fingerprint(&pk),
        line
    ));
    0
}
