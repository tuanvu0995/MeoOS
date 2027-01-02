//! HTTP/1.1 as the sharing server speaks it (docs/network/sharing.md): the request head, chunked bodies, percent
//! encoding, dates and ranges. No I/O and nothing of the system: tested on the host by `tools/test_share.rs`.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The longest request head that is read.
pub const HEAD_MAX: usize = 8192;

pub struct Request {
    pub method: String,
    /// The request target as it was sent (Digest authentication covers these bytes).
    pub target: String,
    headers: Vec<(String, String)>,
}

impl Request {
    /// The value of a header; `name` in lower case.
    pub fn header(&self, name: &str) -> Option<&str> {
        self.headers.iter().find(|(n, _)| n == name).map(|(_, v)| v.as_str())
    }

    pub fn keep_alive(&self) -> bool {
        !self.header("connection").is_some_and(|v| v.eq_ignore_ascii_case("close"))
    }

    pub fn chunked(&self) -> bool {
        self.header("transfer-encoding").is_some_and(|v| v.eq_ignore_ascii_case("chunked"))
    }

    /// The length of the body; `Err` for a header that says nothing sound.
    pub fn length(&self) -> Result<u64, ()> {
        if self.header("transfer-encoding").is_some() && !self.chunked() {
            return Err(());
        }
        let mut all = self.headers.iter().filter(|(n, _)| n == "content-length").map(|(_, v)| v);
        match (all.next(), all.next()) {
            (None, _) => Ok(0),
            // two lengths, or a length beside chunked, is how one request is smuggled inside another
            (Some(_), Some(_)) => Err(()),
            (Some(_), None) if self.chunked() => Err(()),
            (Some(v), None) if !v.is_empty() && v.bytes().all(|b| b.is_ascii_digit()) => v.parse().map_err(|_| ()),
            _ => Err(()),
        }
    }
}

/// Where the head ends (after the empty line), if all of it is there.
pub fn head_end(data: &[u8]) -> Option<usize> {
    data.windows(4).position(|w| w == b"\r\n\r\n").map(|i| i + 4)
}

pub fn parse(head: &[u8]) -> Option<Request> {
    let text = core::str::from_utf8(head).ok()?;
    let mut lines = text.split("\r\n");
    let mut first = lines.next()?.split(' ');
    let (method, target, version) = (first.next()?, first.next()?, first.next()?);
    if first.next().is_some() || !version.starts_with("HTTP/1.") || method.is_empty() {
        return None;
    }
    let mut headers = Vec::new();
    for line in lines.filter(|l| !l.is_empty()) {
        let (name, value) = line.split_once(':')?;
        if name.is_empty() || name.bytes().any(|b| b <= b' ') || headers.len() == 64 {
            return None;
        }
        headers.push((name.to_ascii_lowercase(), String::from(value.trim())));
    }
    Some(Request { method: method.into(), target: target.into(), headers })
}

/// A body sent in chunks, taken apart as it arrives.
#[derive(Default)]
pub struct Chunks {
    state: ChunkState,
    left: u64,
    line: Vec<u8>,
}

#[derive(Default, PartialEq)]
enum ChunkState {
    #[default]
    Size,
    Data,
    DataEnd,
    Trailer,
    Done,
}

impl Chunks {
    pub fn done(&self) -> bool {
        self.state == ChunkState::Done
    }

    /// Takes from `input`: the bytes used, and the part of them that is body. `Err`: not chunked encoding.
    pub fn feed<'a>(&mut self, input: &'a [u8]) -> Result<(usize, &'a [u8]), ()> {
        if self.state == ChunkState::Data {
            let n = self.left.min(input.len() as u64) as usize;
            self.left -= n as u64;
            if self.left == 0 {
                self.state = ChunkState::DataEnd;
            }
            return Ok((n, &input[..n]));
        }
        let mut used = 0;
        while used < input.len() && self.state != ChunkState::Done && self.state != ChunkState::Data {
            let b = input[used];
            used += 1;
            if b != b'\n' {
                if self.line.len() == 256 {
                    return Err(());
                }
                self.line.push(b);
                continue;
            }
            if self.line.pop() != Some(b'\r') {
                return Err(());
            }
            match self.state {
                ChunkState::Size => {
                    let digits = self.line.split(|&c| c == b';').next().unwrap_or(&[]);
                    let s = core::str::from_utf8(digits).map_err(|_| ())?;
                    if s.is_empty() || s.len() > 15 || !s.bytes().all(|c| c.is_ascii_hexdigit()) {
                        return Err(());
                    }
                    self.left = u64::from_str_radix(s, 16).map_err(|_| ())?;
                    self.state = if self.left == 0 { ChunkState::Trailer } else { ChunkState::Data };
                }
                ChunkState::DataEnd if self.line.is_empty() => self.state = ChunkState::Size,
                ChunkState::Trailer if self.line.is_empty() => self.state = ChunkState::Done,
                ChunkState::Trailer => {}
                _ => return Err(()),
            }
            self.line.clear();
        }
        Ok((used, &input[..0]))
    }
}

/// A path as it stands in a URL.
pub fn encode(path: &str) -> String {
    let mut s = String::new();
    for b in path.bytes() {
        match b {
            b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'-' | b'.' | b'_' | b'~' | b'/' => s.push(b as char),
            _ => s.push_str(&format!("%{:02X}", b)),
        }
    }
    s
}

fn decode(s: &str) -> Option<String> {
    let b = s.as_bytes();
    let mut out = Vec::with_capacity(b.len());
    let mut i = 0;
    while i < b.len() {
        if b[i] == b'%' {
            let hex = core::str::from_utf8(b.get(i + 1..i + 3)?).ok()?;
            if !hex.bytes().all(|c| c.is_ascii_hexdigit()) {
                return None;
            }
            let v = u8::from_str_radix(hex, 16).ok()?;
            if v == 0 || v == b'/' {
                return None;
            }
            out.push(v);
            i += 3;
        } else {
            out.push(b[i]);
            i += 1;
        }
    }
    String::from_utf8(out).ok()
}

/// The names of a request target (or of a `Destination` header, which may be a whole URL), decoded. `None` for
/// one that is not sound: "..", an encoded slash or zero, not UTF-8.
pub fn segments(target: &str) -> Option<Vec<String>> {
    let path = match target.split_once("://") {
        Some((_, rest)) => &rest[rest.find('/').unwrap_or(rest.len())..],
        None => target,
    };
    let path = path.split(['?', '#']).next()?;
    let mut out = Vec::new();
    for part in path.split('/').filter(|p| !p.is_empty()) {
        let name = decode(part)?;
        match name.as_str() {
            "." => {}
            ".." => return None,
            _ => out.push(name),
        }
    }
    Some(out)
}

/// `bytes=a-b` of a file of `size` bytes: the first and last byte to send. `None`: send all of it.
/// `Some(Err)`: the range lies outside the file.
pub fn range(header: &str, size: u64) -> Option<Result<(u64, u64), ()>> {
    let spec = header.strip_prefix("bytes=")?;
    let (a, b) = spec.split_once('-')?;
    let (first, last) = match (a.parse::<u64>(), b.parse::<u64>()) {
        (Ok(a), Ok(b)) if a <= b => (a, b.min(size.saturating_sub(1))),
        (Ok(a), Err(_)) if b.is_empty() => (a, size.saturating_sub(1)),
        (Err(_), Ok(n)) if a.is_empty() && n > 0 => (size.saturating_sub(n), size.saturating_sub(1)),
        _ => return None,
    };
    Some(if first < size { Ok((first, last)) } else { Err(()) })
}

/// Seconds since 1970 as HTTP writes a date: "Thu, 01 Jan 1970 00:00:00 GMT".
pub fn date(time: i64) -> String {
    const DAYS: [&str; 7] = ["Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed"];
    const MONTHS: [&str; 12] = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];
    let t = time.max(0);
    let days = t / 86400;
    // Howard Hinnant's civil_from_days
    let z = days + 719468;
    let era = z / 146097;
    let doe = z - era * 146097;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let day = doy - (153 * mp + 2) / 5 + 1;
    let month = if mp < 10 { mp + 3 } else { mp - 9 };
    let year = yoe + era * 400 + i64::from(month <= 2);
    format!(
        "{}, {:02} {} {} {:02}:{:02}:{:02} GMT",
        DAYS[(days % 7) as usize],
        day,
        MONTHS[(month - 1) as usize],
        year,
        t / 3600 % 24,
        t / 60 % 60,
        t % 60
    )
}

pub fn reason(status: u16) -> &'static str {
    match status {
        100 => "Continue",
        200 => "OK",
        201 => "Created",
        204 => "No Content",
        206 => "Partial Content",
        207 => "Multi-Status",
        301 => "Moved Permanently",
        400 => "Bad Request",
        401 => "Unauthorized",
        403 => "Forbidden",
        404 => "Not Found",
        405 => "Method Not Allowed",
        409 => "Conflict",
        412 => "Precondition Failed",
        414 => "URI Too Long",
        416 => "Range Not Satisfiable",
        429 => "Too Many Requests",
        431 => "Request Header Fields Too Large",
        502 => "Bad Gateway",
        507 => "Insufficient Storage",
        _ => "Error",
    }
}

/// The head of an answer. `length` `None`: the connection closes where the body ends.
pub fn head(status: u16, length: Option<u64>, keep: bool, extra: &[(&str, &str)]) -> Vec<u8> {
    let mut s = format!("HTTP/1.1 {} {}\r\n", status, reason(status));
    for (n, v) in extra {
        s.push_str(&format!("{}: {}\r\n", n, v));
    }
    if let Some(n) = length {
        s.push_str(&format!("Content-Length: {}\r\n", n));
    }
    if !keep || length.is_none() {
        s.push_str("Connection: close\r\n");
    }
    s.push_str("Server: MeoOS\r\nX-Content-Type-Options: nosniff\r\n\r\n");
    s.into_bytes()
}
