//! An HTTP/1.x response: the status line, the headers, and the body read as a stream.

use super::{Error, Result, Stream, TlsInfo, Url};
use alloc::boxed::Box;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

/// Longest header, chunk-size or trailer line.
const LINE_MAX: usize = 32 * 1024;
/// All status and header lines of one response together.
const HEAD_MAX: usize = 64 * 1024;

enum Body {
    None,
    Length(u64),
    Chunked { left: u64, done: bool },
    UntilClose,
}

/// A response: status and headers are available at once, the body is read as a stream.
pub struct Response {
    pub status: u16,
    /// As in the status line: "HTTP/1.1".
    pub version: String,
    /// The reason phrase of the status line; may be empty.
    pub reason: String,
    /// In the order received, repeats kept, names as the server wrote them.
    pub headers: Vec<(String, String)>,
    /// The URL that answered: the requested one, or where the redirects led.
    pub url: Url,
    /// TLS details of the connection (`None` for plain `http`).
    pub tls: Option<TlsInfo>,
    stream: Box<dyn Stream>,
    buf: Vec<u8>,
    pos: usize,
    body: Body,
}

impl Response {
    pub(crate) fn read_head(stream: Box<dyn Stream>, tls: Option<TlsInfo>, url: Url, head_only: bool) -> Result<Response> {
        let mut r = Response {
            status: 0,
            version: String::new(),
            reason: String::new(),
            headers: Vec::new(),
            url,
            tls,
            stream,
            buf: Vec::new(),
            pos: 0,
            body: Body::None,
        };
        let mut total = 0;
        loop {
            let line = r.line()?;
            total += line.len() + 2;
            let mut parts = line.splitn(3, ' ');
            let version = parts.next().unwrap_or("");
            let status = parts.next().and_then(|s| s.parse::<u16>().ok()).filter(|s| (100..600).contains(s));
            let (true, Some(status)) = (version.starts_with("HTTP/1."), status) else {
                return Err(Error::Http("not an HTTP/1.x response"));
            };
            r.version = String::from(version);
            r.reason = String::from(parts.next().unwrap_or("").trim());
            r.headers.clear();
            loop {
                let line = r.line()?;
                total += line.len() + 2;
                if total > HEAD_MAX {
                    return Err(Error::Http("header too long"));
                }
                if line.is_empty() {
                    break;
                }
                let (n, v) = line.split_once(':').ok_or(Error::Http("malformed header"))?;
                r.headers.push((n.trim().to_string(), v.trim().to_string()));
            }
            if status >= 200 {
                r.status = status;
                break;
            }
            // 1xx: an interim response, the real one follows
        }
        let chunked = r.header("transfer-encoding").map(|v| v.to_ascii_lowercase().contains("chunked")).unwrap_or(false);
        r.body = if head_only || r.status == 204 || r.status == 304 {
            Body::None
        } else if chunked {
            Body::Chunked { left: 0, done: false }
        } else if let Some(v) = r.header("content-length") {
            Body::Length(v.parse::<u64>().map_err(|_| Error::Http("bad Content-Length"))?)
        } else {
            Body::UntilClose
        };
        Ok(r)
    }

    /// The first header with this name (any case), if present.
    pub fn header(&self, name: &str) -> Option<&str> {
        self.headers.iter().find(|(n, _)| n.eq_ignore_ascii_case(name)).map(|(_, v)| v.as_str())
    }

    /// Bytes of body still to come, if the server announced the length.
    pub fn content_length(&self) -> Option<u64> {
        match self.body {
            Body::Length(n) => Some(n),
            Body::None => Some(0),
            _ => None,
        }
    }

    /// Read the next part of the body. `Ok(0)` is the end. A body that stops before its announced length, or
    /// a TLS connection cut without the closing alert, is [`Error::Closed`].
    pub fn read(&mut self, out: &mut [u8]) -> Result<usize> {
        if out.is_empty() {
            return Ok(0);
        }
        match self.body {
            Body::None => Ok(0),
            Body::Length(0) => Ok(0),
            Body::Length(left) => {
                let want = out.len().min(left.min(usize::MAX as u64) as usize);
                let n = self.raw(&mut out[..want])?;
                if n == 0 {
                    return Err(Error::Closed);
                }
                self.body = Body::Length(left - n as u64);
                Ok(n)
            }
            Body::UntilClose => self.raw(out),
            Body::Chunked { done: true, .. } => Ok(0),
            Body::Chunked { mut left, .. } => {
                if left == 0 {
                    let line = self.line()?;
                    let size = line.split(';').next().unwrap_or("").trim();
                    left = u64::from_str_radix(size, 16).map_err(|_| Error::Http("bad chunk size"))?;
                    if left == 0 {
                        while !self.line()?.is_empty() {}      // trailers
                        self.body = Body::Chunked { left: 0, done: true };
                        return Ok(0);
                    }
                }
                let want = out.len().min(left.min(usize::MAX as u64) as usize);
                let n = self.raw(&mut out[..want])?;
                if n == 0 {
                    return Err(Error::Closed);
                }
                left -= n as u64;
                if left == 0 && !self.line()?.is_empty() {
                    return Err(Error::Http("bad chunk end"));
                }
                self.body = Body::Chunked { left, done: false };
                Ok(n)
            }
        }
    }

    /// Read the whole body into memory, refusing more than `limit` bytes with [`Error::TooLarge`].
    pub fn read_to_end(&mut self, limit: usize) -> Result<Vec<u8>> {
        if self.content_length().map(|n| n > limit as u64).unwrap_or(false) {
            return Err(Error::TooLarge);
        }
        let mut v = Vec::new();
        let mut chunk = [0u8; 1024];
        loop {
            let n = self.read(&mut chunk)?;
            if n == 0 {
                return Ok(v);
            }
            if v.len() + n > limit {
                return Err(Error::TooLarge);
            }
            v.extend_from_slice(&chunk[..n]);
        }
    }

    /// Give up the connection without reading the rest of the body.
    pub(crate) fn close(&mut self) {
        self.stream.shutdown();
    }

    /// Bytes from the connection, through the read-ahead buffer.
    fn raw(&mut self, out: &mut [u8]) -> Result<usize> {
        if self.pos < self.buf.len() {
            let n = out.len().min(self.buf.len() - self.pos);
            out[..n].copy_from_slice(&self.buf[self.pos..self.pos + n]);
            self.pos += n;
            return Ok(n);
        }
        self.stream.read(out)
    }

    /// One line without its line ending.
    fn line(&mut self) -> Result<String> {
        let mut scanned = self.pos;
        loop {
            if let Some(i) = self.buf[scanned..].iter().position(|&c| c == b'\n') {
                let end = scanned + i;
                let line = String::from_utf8_lossy(&self.buf[self.pos..end]).trim_end_matches('\r').to_string();
                self.pos = end + 1;
                return Ok(line);
            }
            if self.buf.len() - self.pos > LINE_MAX {
                return Err(Error::Http("header too long"));
            }
            // drop what was consumed, or a long chunked body would grow the buffer without end
            self.buf.drain(..self.pos);
            self.pos = 0;
            scanned = self.buf.len();
            self.buf.resize(scanned + 1024, 0);
            let n = self.stream.read(&mut self.buf[scanned..]);
            self.buf.truncate(scanned + *n.as_ref().unwrap_or(&0));
            if n? == 0 {
                return Err(Error::Closed);
            }
        }
    }
}

impl Drop for Response {
    fn drop(&mut self) {
        self.close();
    }
}
