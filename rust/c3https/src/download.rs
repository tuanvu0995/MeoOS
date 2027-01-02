//! Downloading to a file, in pieces, with progress and resume (docs/network/https.md).

use super::{Client, Error, Request, Response, Result, Url};
use alloc::format;
use alloc::string::String;
use meokit::fs;

/// Bytes read from the connection and written to the file at a time.
const CHUNK: usize = 16 * 1024;

/// How far a download is.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Progress {
    /// Bytes of the file that are there, including those of an earlier attempt that was resumed.
    pub done: u64,
    /// Size of the whole file, if the server said.
    pub total: Option<u64>,
}

/// A finished download.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Download {
    /// 200, 206 (resumed) or 416 (the file was already complete).
    pub status: u16,
    /// Size of the file now.
    pub bytes: u64,
    /// Bytes that were kept from an earlier attempt; 0 when the file was written from the start.
    pub resumed_from: u64,
    /// The URL that answered.
    pub url: Url,
}

/// `Content-Range: bytes 100-199/200` or `bytes */200`: the first byte, if any, and the whole size, if known.
fn content_range(value: &str) -> Option<(Option<u64>, Option<u64>)> {
    let (range, total) = value.trim().strip_prefix("bytes ")?.split_once('/')?;
    let start = match range.trim() {
        "*" => None,
        r => Some(r.split_once('-')?.0.parse().ok()?),
    };
    Some((start, total.trim().parse().ok()))
}

/// Where the body goes: straight into the file (resume keeps what has arrived when it fails), or into a
/// temporary file that replaces the target only when everything has arrived.
enum Target {
    Direct(fs::File),
    Whole(fs::Replacement),
}

impl Target {
    fn write(&mut self, data: &[u8]) -> Result<()> {
        match self {
            Target::Direct(f) => f.write_all(data)?,
            Target::Whole(r) => r.write(data)?,
        }
        Ok(())
    }
}

impl Client {
    /// Send `req` and write the response body to the file `path`, never holding more than a small part of it
    /// in memory. `progress` is called before the first piece and after each one; returning false stops the
    /// download with [`Error::Aborted`].
    ///
    /// Only a 2xx answer is written; any other status is [`Error::Status`] and the file is not touched.
    ///
    /// Without `resume`, the file appears (or is replaced) only when it is complete; a failure leaves what was
    /// there before. With `resume`, the file is written in place and a failure keeps what has arrived; a
    /// later call continues it with a `Range` request:
    ///
    /// * 206: the rest is appended;
    /// * 200 (the server ignores `Range`): the file is written again from the start;
    /// * 416 and the file has the size the server names: it is complete already.
    ///
    /// The client cannot tell whether the file on the server changed between two attempts. A caller that
    /// knows the `ETag` adds `If-Range`, and checks a checksum where one exists.
    pub fn download(
        &self,
        req: &Request<'_>,
        path: &str,
        resume: bool,
        progress: &mut dyn FnMut(Progress) -> bool,
    ) -> Result<Download> {
        // the replacement of a file needs to know its folder
        let path = &if path.starts_with('/') {
            String::from(path)
        } else {
            fs::join(&fs::current_dir().unwrap_or_else(|| String::from("/")), path)
        };
        // through a symbolic link it is the file the link leads to that is resumed or replaced, as a save does; a
        // link that leads nowhere is not written through (the opens below meet no link)
        let path = &fs::canonicalize_for_write(path).unwrap_or_else(|_| path.clone());
        let have = match fs::metadata(path) {
            Ok(m) if resume && !m.is_dir && !m.is_device && !m.is_link => m.size,
            _ => 0,
        };
        let range: String = format!("bytes={}-", have);
        let mut headers = req.headers.clone();
        if have > 0 {
            headers.push(("Range", &range));
        }
        let req = Request { method: req.method, url: req.url, headers, body: req.body };
        let resp = self.send(&req)?;

        let span = resp.header("content-range").and_then(content_range);
        match resp.status {
            416 if have > 0 && span == Some((None, Some(have))) => {
                Ok(Download { status: 416, bytes: have, resumed_from: have, url: resp.url.clone() })
            }
            206 if have > 0 => {
                if span.and_then(|(start, _)| start) != Some(have) {
                    return Err(Error::Http("the server resumed at the wrong place"));
                }
                let file = fs::File::open_no_follow(path, fs::Mode::Append)?;
                receive(resp, Target::Direct(file), have, progress)
            }
            200..=299 => {
                let target = if resume {
                    Target::Direct(fs::File::open_no_follow(path, fs::Mode::Write)?)
                } else {
                    Target::Whole(fs::Replacement::new(path)?)
                };
                receive(resp, target, 0, progress)
            }
            status => Err(Error::Status(status)),
        }
    }
}

fn receive(mut resp: Response, mut target: Target, from: u64, progress: &mut dyn FnMut(Progress) -> bool) -> Result<Download> {
    let total = resp.content_length().and_then(|n| n.checked_add(from));
    let mut done = from;
    let mut buf = alloc::vec![0u8; CHUNK];
    loop {
        if !progress(Progress { done, total }) {
            return Err(Error::Aborted);
        }
        let n = resp.read(&mut buf)?;
        if n == 0 {
            break;
        }
        target.write(&buf[..n])?;
        done += n as u64;
    }
    match target {
        Target::Direct(mut f) => f.sync()?,
        Target::Whole(r) => r.commit()?,
    }
    Ok(Download { status: resp.status, bytes: done, resumed_from: from, url: resp.url.clone() })
}
