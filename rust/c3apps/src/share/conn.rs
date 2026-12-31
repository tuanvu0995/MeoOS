//! One connection: the request is read, checked and answered without ever waiting for the other side. Files go
//! through fixed buffers, so their size costs no memory.

use alloc::string::String;
use alloc::vec::Vec;

use meokit::fs::{File, Mode, Seek};
use meokit::share::{Socket, Stall};

use super::files::{self, Target};
use super::http::{self, Chunks, Request};
use super::methods::{self, Upload};
use super::Server;

/// Bytes moved between a socket and a file in one step.
pub const CHUNK: usize = 16 * 1024;
/// The longest body of a request that is not a file (the XML of PROPFIND, LOCK and PROPPATCH).
const SMALL_BODY: u64 = 64 * 1024;
/// A connection on which nothing moves for this long is closed.
const IDLE_MS: u64 = 30_000;
/// After an answer that ends a connection with its request unread: how long what still arrives is taken.
const LINGER_MS: u64 = 2_000;

/// An answer on its way.
pub struct Reply {
    pub head: Vec<u8>,
    pub body: Vec<u8>,
    /// A file and the bytes of it still to send, after `head`.
    pub file: Option<(File, u64)>,
    pub close: bool,
}

pub enum Sink {
    Upload(Upload),
    Discard,
}

enum Length {
    Fixed(u64),
    Chunked(Chunks),
}

enum State {
    /// Waiting for the head of a request.
    Head,
    /// Taking its body; then the request is carried out.
    Body { req: Request, target: Option<Target>, sink: Sink, length: Length, taken: u64 },
    /// Sending the answer.
    Send { reply: Reply, sent: usize },
    /// The answer is out and the connection ends: what still arrives is dropped, so that the answer is not lost.
    Linger { since: u64, unread: bool },
}

pub struct Conn {
    pub sock: Socket,
    pub addr: [u8; 4],
    input: Vec<u8>,
    state: State,
    /// When bytes last moved.
    pub last: u64,
}

impl Conn {
    pub fn new(sock: Socket, addr: [u8; 4], now: u64) -> Conn {
        Conn { sock, addr, input: Vec::new(), state: State::Head, last: now }
    }

    pub fn wants_write(&self) -> bool {
        matches!(self.state, State::Send { .. })
    }

    /// Between two requests with nothing arrived: it may be closed to make room for another.
    pub fn idle(&self) -> bool {
        matches!(self.state, State::Head) && self.input.is_empty()
    }

    pub fn expired(&self, now: u64) -> bool {
        match self.state {
            State::Linger { since, .. } => now - since > LINGER_MS,
            _ => now - self.last > IDLE_MS,
        }
    }

    /// Moves what can be moved. False: the connection is over.
    pub fn step(&mut self, srv: &mut Server, buf: &mut [u8], now: u64) -> bool {
        if !self.wants_write() {
            match self.sock.recv(buf) {
                Ok(0) => return false,
                Ok(n) => {
                    self.last = now;
                    if !matches!(self.state, State::Linger { .. }) {
                        self.input.extend_from_slice(&buf[..n]);
                    }
                }
                Err(Stall::Later) => {}
                Err(Stall::Broken) => return false,
            }
        }
        // a request after another may be in the buffer already: go on while there is something to do
        loop {
            match core::mem::replace(&mut self.state, State::Head) {
                State::Head => {
                    if !self.head(srv, now) {
                        return true;
                    }
                }
                State::Body { req, target, mut sink, mut length, mut taken } => {
                    match take(&mut self.input, &mut sink, &mut length, &mut taken) {
                        Ok(false) => {
                            self.state = State::Body { req, target, sink, length, taken };
                            return true;
                        }
                        Ok(true) => {
                            let reply = methods::act(srv, &req, target, sink);
                            self.state = State::Send { reply, sent: 0 };
                        }
                        Err(status) => {
                            methods::drop_sink(sink);
                            self.state = State::Send { reply: methods::plain(status, false, &[]), sent: 0 };
                        }
                    }
                }
                State::Send { mut reply, mut sent } => match self.send(&mut reply, &mut sent, buf, now) {
                    Ok(false) => {
                        self.state = State::Send { reply, sent };
                        return true;
                    }
                    Ok(true) if reply.close => {
                        self.state = State::Linger { since: now, unread: true };
                        self.input.clear();
                        return true;
                    }
                    Ok(true) => {}
                    Err(()) => return false,
                },
                State::Linger { since, unread } => {
                    self.state = State::Linger { since, unread };
                    return true;
                }
            }
        }
    }

    /// Reads a request head, if one is there. False: more bytes are needed.
    fn head(&mut self, srv: &mut Server, now: u64) -> bool {
        let Some(end) = http::head_end(&self.input) else {
            if self.input.len() < http::HEAD_MAX {
                return false;
            }
            self.state = State::Send { reply: methods::plain(431, false, &[]), sent: 0 };
            return true;
        };
        let req = if end <= http::HEAD_MAX { http::parse(&self.input[..end]) } else { None };
        self.input.drain(..end);
        let Some((req, length)) = req.and_then(|r| r.length().ok().map(|n| (r, n))) else {
            self.state = State::Send { reply: methods::plain(400, false, &[]), sent: 0 };
            return true;
        };
        let has_body = length > 0 || req.chunked();
        match methods::begin(srv, &req, self.addr, now) {
            Err(mut reply) => {
                // the body of a refused request is never read: the connection ends with it
                reply.close |= has_body;
                self.state = State::Send { reply, sent: 0 };
            }
            Ok((target, sink)) => {
                if !matches!(sink, Sink::Upload(_)) && length > SMALL_BODY {
                    self.state = State::Send { reply: methods::plain(400, false, &[]), sent: 0 };
                    return true;
                }
                if has_body && req.header("expect").is_some_and(|v| v.eq_ignore_ascii_case("100-continue")) {
                    // nothing else is on its way out, so these few bytes fit the send buffer
                    let _ = self.sock.send(b"HTTP/1.1 100 Continue\r\n\r\n");
                }
                let length = if req.chunked() { Length::Chunked(Chunks::default()) } else { Length::Fixed(length) };
                self.state = State::Body { req, target, sink, length, taken: 0 };
            }
        }
        true
    }

    /// `Ok(true)`: all of the answer is out.
    fn send(&mut self, reply: &mut Reply, sent: &mut usize, buf: &mut [u8], now: u64) -> Result<bool, ()> {
        loop {
            let head = reply.head.len();
            let part: &[u8] = if *sent < head {
                &reply.head[*sent..]
            } else if *sent - head < reply.body.len() {
                &reply.body[*sent - head..]
            } else {
                let Some((file, left)) = reply.file.as_mut() else { return Ok(true) };
                if *left == 0 {
                    return Ok(true);
                }
                let want = (*left).min(buf.len() as u64) as usize;
                // a file that got shorter: what was promised cannot be kept
                let n = file.read(&mut buf[..want]).map_err(drop)?;
                if n == 0 {
                    return Err(());
                }
                let wrote = match self.sock.send(&buf[..n]) {
                    Ok(w) => w,
                    Err(Stall::Later) => 0,
                    Err(Stall::Broken) => return Err(()),
                };
                *left -= wrote as u64;
                if wrote < n {
                    file.seek(Seek::Current(wrote as i64 - n as i64)).map_err(drop)?;
                    if wrote > 0 {
                        self.last = now;
                    }
                    return Ok(false);
                }
                self.last = now;
                // one block for each turn, so that one download does not hold the others up
                return Ok(*left == 0);
            };
            match self.sock.send(part) {
                Ok(n) => {
                    *sent += n;
                    self.last = now;
                }
                Err(Stall::Later) => return Ok(false),
                Err(Stall::Broken) => return Err(()),
            }
        }
    }
}

/// Moves body bytes from `input` to their sink. `Ok(true)`: the body is complete.
fn take(input: &mut Vec<u8>, sink: &mut Sink, length: &mut Length, taken: &mut u64) -> Result<bool, u16> {
    let mut at = 0;
    let done = loop {
        let part = match length {
            Length::Fixed(0) => break true,
            Length::Fixed(left) => {
                let n = (*left).min((input.len() - at) as u64) as usize;
                if n == 0 {
                    break false;
                }
                *left -= n as u64;
                at += n;
                &input[at - n..at]
            }
            Length::Chunked(c) => {
                if c.done() {
                    break true;
                }
                if at == input.len() {
                    break false;
                }
                let (used, data) = c.feed(&input[at..]).map_err(|_| 400u16)?;
                at += used;
                data
            }
        };
        *taken += part.len() as u64;
        match sink {
            Sink::Upload(u) => u.write(part)?,
            Sink::Discard if *taken > SMALL_BODY => return Err(400),
            Sink::Discard => {}
        }
    };
    input.drain(..at);
    Ok(done)
}

/// Opens a file to send: from `first`, `count` bytes.
pub fn open_part(path: &str, first: u64) -> Result<File, u16> {
    let mut f = File::open_no_follow(path, Mode::Read).map_err(files::status_of)?;
    if first > 0 {
        f.seek(Seek::Start(first)).map_err(files::status_of)?;
    }
    Ok(f)
}

/// An answer that is all in memory.
pub fn reply(status: u16, keep: bool, extra: &[(&str, &str)], body: String) -> Reply {
    let head = http::head(status, Some(body.len() as u64), keep, extra);
    Reply { head, body: body.into_bytes(), file: None, close: !keep }
}
