//! `http://` and `https://` URLs.

use super::{Error, Result};
use alloc::string::{String, ToString};
use core::fmt;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Url {
    pub https: bool,
    /// Host name or IPv4 address, lower case.
    pub host: String,
    pub port: u16,
    /// Path and query, always starting with `/`.
    pub path: String,
}

impl Url {
    pub fn parse(s: &str) -> Result<Url> {
        let (https, rest) = if let Some(r) = strip_prefix_nocase(s, "https://") {
            (true, r)
        } else if let Some(r) = strip_prefix_nocase(s, "http://") {
            (false, r)
        } else if s.split(['/', '?', '#']).next().is_some_and(|a| a.ends_with(':')) && s.contains("://") {
            return Err(Error::UnsupportedScheme);
        } else {
            (false, s)
        };
        let rest = rest.split('#').next().unwrap_or("");
        let cut = rest.find(['/', '?']).unwrap_or(rest.len());
        let (authority, tail) = rest.split_at(cut);
        if authority.contains('@') {
            return Err(Error::BadUrl);
        }
        let (host, port) = match authority.rsplit_once(':') {
            Some((h, p)) => (h, p.parse::<u16>().ok().filter(|&p| p != 0).ok_or(Error::BadUrl)?),
            None => (authority, if https { 443 } else { 80 }),
        };
        let ok = |c: u8| c.is_ascii_alphanumeric() || c == b'-' || c == b'.' || c == b'_';
        if host.is_empty() || host.len() > 253 || !host.bytes().all(ok) {
            return Err(Error::BadUrl);
        }
        if tail.bytes().any(|c| c <= b' ' || c == 0x7f) {
            return Err(Error::BadUrl);
        }
        let path = if tail.starts_with('/') { tail.to_string() } else { alloc::format!("/{}", tail) };
        Ok(Url { https, host: host.to_ascii_lowercase(), port, path })
    }

    /// The URL a `Location` header points to, seen from this URL.
    pub fn join(&self, location: &str) -> Result<Url> {
        // an absolute URL: "scheme://" before any path (a query may well contain another URL)
        let start = location.split(['/', '?', '#']).next().unwrap_or("");
        if start.ends_with(':') && location[start.len()..].starts_with("//") {
            return Url::parse(location);
        }
        let mut u = self.clone();
        if let Some(rest) = location.strip_prefix("//") {
            return Url::parse(&alloc::format!("{}://{}", if self.https { "https" } else { "http" }, rest));
        }
        let location = location.split('#').next().unwrap_or("");
        if location.bytes().any(|c| c <= b' ' || c == 0x7f) {
            return Err(Error::BadUrl);
        }
        if location.starts_with('/') {
            u.path = location.to_string();
        } else if location.is_empty() || location.starts_with('?') {
            let base = self.path.split('?').next().unwrap_or("/");
            u.path = alloc::format!("{}{}", base, location);
        } else {
            let base = self.path.split('?').next().unwrap_or("/");
            let dir = &base[..base.rfind('/').map(|i| i + 1).unwrap_or(0)];
            u.path = alloc::format!("{}{}", dir, location);
        }
        Ok(u)
    }

    /// True when a request to `other` goes to the same server over the same kind of connection.
    pub fn same_origin(&self, other: &Url) -> bool {
        self.https == other.https && self.host == other.host && self.port == other.port
    }

    /// The value of the `Host` header.
    pub fn authority(&self) -> String {
        if self.port == if self.https { 443 } else { 80 } {
            self.host.clone()
        } else {
            alloc::format!("{}:{}", self.host, self.port)
        }
    }
}

impl fmt::Display for Url {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}://{}{}", if self.https { "https" } else { "http" }, self.authority(), self.path)
    }
}

fn strip_prefix_nocase<'a>(s: &'a str, prefix: &str) -> Option<&'a str> {
    if s.len() >= prefix.len() && s.is_char_boundary(prefix.len()) && s[..prefix.len()].eq_ignore_ascii_case(prefix) {
        Some(&s[prefix.len()..])
    } else {
        None
    }
}
