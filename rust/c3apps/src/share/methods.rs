//! The methods of HTTP and WebDAV (class 1 and 2) on a share. [`begin`] decides from the head of a request
//! whether it may go on; [`act`] carries it out once its body has arrived.

use alloc::format;
use alloc::string::{String, ToString};

use meokit::fs::{self, File};
use meokit::share::Share;

use super::conn::{self, reply, Reply, Sink};
use super::digest::{self, Verdict};
use super::files::{self, Target};
use super::http::{self, Request};
use super::pages::{self, Item};
use super::Server;

const ALLOW: &str = "OPTIONS, GET, HEAD, PUT, DELETE, MKCOL, COPY, MOVE, PROPFIND, PROPPATCH, LOCK, UNLOCK";
const XML: (&str, &str) = ("Content-Type", "application/xml; charset=utf-8");
const PAGE: [(&str, &str); 3] = [
    ("Content-Type", "text/html; charset=utf-8"),
    ("Cache-Control", "no-store"),
    ("Referrer-Policy", "no-referrer"),
];

/// A file being received: written beside its name, and given the name when all of it is there.
pub struct Upload {
    file: Option<File>,
    part: String,
}

impl Upload {
    pub fn write(&mut self, data: &[u8]) -> Result<(), u16> {
        match self.file.as_mut() {
            Some(f) => f.write_all(data).map_err(files::status_of),
            None => Ok(()), // a file that is taken and forgotten
        }
    }
}

impl Drop for Upload {
    /// An upload that did not finish leaves nothing behind.
    fn drop(&mut self) {
        if self.file.take().is_some() {
            let _ = fs::remove(&self.part);
        }
    }
}

pub fn drop_sink(sink: Sink) {
    drop(sink);
}

pub fn plain(status: u16, keep: bool, extra: &[(&str, &str)]) -> Reply {
    reply(status, keep, extra, String::new())
}

fn writes(method: &str) -> bool {
    matches!(method, "PUT" | "DELETE" | "MKCOL" | "COPY" | "MOVE" | "PROPPATCH" | "LOCK" | "UNLOCK")
}

/// Checks the address, the sign-in and the right to write. `Err`: the answer of a request that goes no further.
pub fn begin(srv: &mut Server, req: &Request, addr: [u8; 4], now: u64) -> Result<(Option<Target>, Sink), Reply> {
    let keep = req.keep_alive();
    let method = req.method.as_str();
    if method == "OPTIONS" {
        return Ok((None, Sink::Discard)); // says only what the server can do; Finder asks before it signs in
    }
    let names = http::segments(&req.target).ok_or_else(|| plain(400, keep, &[]))?;
    let target = files::resolve(&srv.shares, &names).map_err(|s| plain(s, keep, &[]))?;
    let (share, hash) = &srv.shares[target.share];
    let realm = format!("MeoOS {}", share.name);
    let who = (srv.user.as_str(), realm.as_str(), hash.as_str());
    let auth = req.header("authorization");
    match srv.guard.check(meokit::share::md5, auth, method, &req.target, who, addr, now) {
        Verdict::Granted => {}
        Verdict::Wait(seconds) => return Err(plain(429, keep, &[("Retry-After", &seconds.to_string())])),
        Verdict::Challenge { stale } => {
            let Some(random) = meokit::random::bytes::<16>() else { return Err(plain(403, keep, &[])) };
            let nonce = srv.guard.issue(random, now);
            let c = digest::challenge(&realm, &nonce, stale);
            return Err(plain(401, keep, &[("WWW-Authenticate", &c)]));
        }
    }
    srv.visit(addr, target.share, now);
    if writes(method) && !srv.shares[target.share].0.write {
        return Err(plain(403, keep, &[]));
    }
    let sink = if method == "PUT" { Sink::Upload(start_upload(srv, &target).map_err(|s| plain(s, keep, &[]))?) } else { Sink::Discard };
    Ok((Some(target), sink))
}

fn start_upload(srv: &mut Server, t: &Target) -> Result<Upload, u16> {
    if t.apple {
        return Ok(Upload { file: None, part: String::new() });
    }
    if t.root || fs::metadata(&t.path).is_ok_and(|m| m.is_dir) {
        return Err(405);
    }
    for _ in 0..8 {
        srv.uploads = srv.uploads.wrapping_add(1);
        let part = files::part_path(&t.path, srv.uploads)?;
        match File::create_new(&part) {
            Ok(f) => return Ok(Upload { file: Some(f), part }),
            Err(e) if -e.0 == 17 => continue,
            Err(e) => return Err(files::status_of(e)),
        }
    }
    Err(409)
}

fn finish_upload(mut u: Upload, t: &Target) -> Result<u16, u16> {
    let Some(file) = u.file.take() else { return Ok(201) };
    drop(file);
    let existed = files::exists(&t.path);
    if let Err(e) = fs::rename(&u.part, &t.path) {
        let _ = fs::remove(&u.part);
        return Err(files::status_of(e));
    }
    Ok(if existed { 204 } else { 201 })
}

/// Carries a request out. The sign-in has been checked.
pub fn act(srv: &mut Server, req: &Request, target: Option<Target>, sink: Sink) -> Reply {
    let keep = req.keep_alive();
    let Some(t) = target else {
        return plain(200, keep, &[("DAV", "1, 2"), ("Allow", ALLOW), ("MS-Author-Via", "DAV")]);
    };
    let share = srv.shares[t.share].0.clone();
    let done = match req.method.as_str() {
        "GET" | "HEAD" => get(&share, req, &t, keep),
        "PROPFIND" => propfind(req, &t, keep),
        "PUT" => match sink {
            Sink::Upload(u) => finish_upload(u, &t).map(|s| plain(s, keep, &[])),
            Sink::Discard => Err(400),
        },
        "DELETE" => delete(&t, keep),
        "MKCOL" => make_folder(&t, keep),
        "COPY" | "MOVE" => transfer(srv, req, &t, keep),
        "PROPPATCH" => Ok(reply(207, keep, &[XML], pages::prop_set(&t.url))),
        "LOCK" => lock(req, &t, keep),
        "UNLOCK" => Ok(plain(204, keep, &[])),
        _ => Ok(plain(405, keep, &[("Allow", ALLOW)])),
    };
    done.unwrap_or_else(|status| plain(status, keep, &[]))
}

fn base(t: &Target) -> &str {
    t.url.rsplit('/').next().unwrap_or("")
}

fn get(share: &Share, req: &Request, t: &Target, keep: bool) -> Result<Reply, u16> {
    if t.apple {
        return Err(404);
    }
    let it = files::item(&t.path, base(t))?;
    let head_only = req.method == "HEAD";
    if it.dir {
        let list = files::entries(&t.path)?;
        let items = list.iter().map(|e| Item { name: &e.name, dir: e.is_dir, size: e.size, time: 0 });
        let title = if t.root { share.name.as_str() } else { base(t) };
        let mut r = reply(200, keep, &PAGE, pages::listing(title, &t.url, share.write, items));
        if head_only {
            r.body.clear();
        }
        return Ok(r);
    }
    // never shown inside the server's own page: a shared HTML file could otherwise act with the sign-in
    let mut extra = alloc::vec![
        ("Content-Type", "application/octet-stream"),
        ("Content-Disposition", "attachment"),
        ("Accept-Ranges", "bytes"),
    ];
    let modified = http::date(it.time);
    extra.push(("Last-Modified", &modified));
    let (mut status, mut first, mut count) = (200, 0, it.size);
    let span;
    match req.header("range").and_then(|h| http::range(h, it.size)) {
        Some(Ok((a, b))) => {
            (status, first, count) = (206, a, b - a + 1);
            span = format!("bytes {}-{}/{}", a, b, it.size);
            extra.push(("Content-Range", &span));
        }
        Some(Err(())) => {
            span = format!("bytes */{}", it.size);
            return Ok(plain(416, keep, &[("Content-Range", &span)]));
        }
        None => {}
    }
    let file = if head_only { None } else { Some((conn::open_part(&t.path, first)?, count)) };
    Ok(Reply { head: http::head(status, Some(count), keep, &extra), body: alloc::vec::Vec::new(), file, close: !keep })
}

fn propfind(req: &Request, t: &Target, keep: bool) -> Result<Reply, u16> {
    if t.apple {
        return Err(404);
    }
    let it = files::item(&t.path, base(t))?;
    let mut s = String::from(pages::MULTI_START);
    s.push_str(&pages::prop(&t.url, &it));
    // "infinity" is answered as 1: a whole tree would not fit
    if it.dir && req.header("depth") != Some("0") {
        for e in files::entries(&t.path)? {
            let path = fs::join(&t.path, &e.name);
            let time = fs::modified(&path).map(|m| m.0).unwrap_or(0);
            let child = Item { name: &e.name, dir: e.is_dir, size: e.size, time };
            s.push_str(&pages::prop(&fs::join(&t.url, &e.name), &child));
        }
    }
    s.push_str(pages::MULTI_END);
    Ok(reply(207, keep, &[XML], s))
}

fn delete(t: &Target, keep: bool) -> Result<Reply, u16> {
    if t.root {
        return Err(403);
    }
    if !t.apple {
        files::remove_tree(&t.path, 0)?;
    }
    Ok(plain(204, keep, &[]))
}

fn make_folder(t: &Target, keep: bool) -> Result<Reply, u16> {
    if files::exists(&t.path) {
        return Err(405);
    }
    fs::create_dir(&t.path).map_err(|e| if -e.0 == 2 { 409 } else { files::status_of(e) })?;
    Ok(plain(201, keep, &[]))
}

fn transfer(srv: &Server, req: &Request, t: &Target, keep: bool) -> Result<Reply, u16> {
    let names = req.header("destination").and_then(http::segments).ok_or(400u16)?;
    let to = files::resolve(&srv.shares, &names)?;
    if t.apple || to.apple {
        return Ok(plain(201, keep, &[]));
    }
    // between two shares is between two sign-ins: refused, as a client of another server would be
    if to.share != t.share {
        return Err(502);
    }
    let inside = |a: &str, b: &str| a == b || a.strip_prefix(b).is_some_and(|r| r.starts_with('/'));
    if t.root || to.root || inside(&to.path, &t.path) || inside(&t.path, &to.path) {
        return Err(403);
    }
    let existed = files::exists(&to.path);
    if existed {
        if req.header("overwrite") == Some("F") {
            return Err(412);
        }
        files::remove_tree(&to.path, 0)?;
    }
    let done = if req.method == "MOVE" { fs::rename(&t.path, &to.path) } else { fs::copy_all(&t.path, &to.path) };
    done.map_err(|e| if -e.0 == 2 { 409 } else { files::status_of(e) })?;
    Ok(plain(if existed { 204 } else { 201 }, keep, &[]))
}

fn lock(req: &Request, t: &Target, keep: bool) -> Result<Reply, u16> {
    let random = meokit::random::bytes::<16>().ok_or(403u16)?;
    let token: String = random.iter().map(|b| format!("{:02x}", b)).collect();
    let token = format!("opaquelocktoken:{}", token);
    let mut status = 200;
    // a lock on a name that is free makes the empty file (RFC 4918, 7.3); a refresh has an If header
    if !t.apple && req.header("if").is_none() && !files::exists(&t.path) {
        File::create_new(&t.path).map_err(|e| if -e.0 == 2 { 409 } else { files::status_of(e) })?;
        status = 201;
    }
    let held = format!("<{}>", token);
    Ok(reply(status, keep, &[XML, ("Lock-Token", &held)], pages::lock(&t.url, &token)))
}
