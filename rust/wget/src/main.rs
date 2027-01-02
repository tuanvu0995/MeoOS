//! The program of `wget` and `curl` (curl.rs); it looks at the name it was called by.
//!
//! wget: download an `http://` or `https://` URL to a file or to the output (docs/network/https.md).
//!
//!     wget <url> [-O file|-]
//!
//! Exit codes: 0 success, 1 failure, 2 wrong usage.
//!
//! A crate of its own, not one of the programs of c3apps: the cryptography under HTTPS needs the FP/SIMD
//! registers (docs/network/https-design.md).
#![no_std]
#![no_main]

extern crate alloc;

mod curl;

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use c3https::{Client, Error, Request, Result, Url};
use core::ffi::{c_char, c_int, c_void};

extern "C" {
    fn vfs_write(fd: c_int, buf: *const c_void, n: u32) -> c_int;
}

pub(crate) const STDOUT: c_int = 1;
const STDERR: c_int = 2;

/// Write all of `data` to an open descriptor.
pub(crate) fn write_all(fd: c_int, mut data: &[u8]) -> Result<()> {
    while !data.is_empty() {
        let len = data.len().min(0x4000_0000) as u32;
        let done = unsafe { vfs_write(fd, data.as_ptr() as *const c_void, len) };
        if done <= 0 {
            return Err(Error::Aborted);
        }
        data = &data[done as usize..];
    }
    Ok(())
}

const OK: c_int = 0;
const FAILURE: c_int = 1;
const USAGE: c_int = 2;

pub(crate) fn report(message: &str) {
    let _ = write_all(STDERR, format!("{message}\n").as_bytes());
}

/// The last part of the URL's path, without the query.
pub(crate) fn file_name(url: &str) -> Result<String> {
    let url = Url::parse(url)?;
    let path = url.path.split('?').next().unwrap_or("");
    let name = path.rsplit('/').next().unwrap_or("");
    Ok(String::from(if name.is_empty() || name == "." || name == ".." { "index.html" } else { name }))
}

/// `-O -`: the body goes to the output as it arrives.
fn print(client: &Client, url: &str) -> Result<()> {
    let mut resp = client.get(url)?;
    if !(200..300).contains(&resp.status) {
        return Err(Error::Status(resp.status));
    }
    let mut buf = [0u8; 2048];
    loop {
        let n = resp.read(&mut buf)?;
        if n == 0 {
            return Ok(());
        }
        // whoever reads the output has gone: there is nobody to tell
        write_all(STDOUT, &buf[..n])?;
    }
}

fn fetch(url: &str, out: Option<&str>) -> Result<()> {
    let client = Client::new();
    if out == Some("-") {
        return print(&client, url);
    }
    let name = match out {
        Some(name) => String::from(name),
        None => file_name(url)?,
    };
    let done = client.download(&Request::get(url), &name, false, &mut |_| true)?;
    report(&format!("'{name}' saved [{} bytes]", done.bytes));
    Ok(())
}

fn run(args: &[String]) -> c_int {
    let name = args.first().map_or("", |a| a.rsplit('/').next().unwrap_or(""));
    if name == "curl" {
        return curl::run(&args[1..]);
    }
    let words: Vec<&str> = args.iter().skip(1).map(String::as_str).collect();
    let (url, out) = match words[..] {
        ["-O", out, url] => (url, Some(out)),
        [url, "-O", out] => (url, Some(out)),
        [url] => (url, None),
        _ => {
            report("usage: wget <url> [-O file|-]");
            return USAGE;
        }
    };
    match fetch(url, out) {
        Ok(()) => OK,
        Err(e) => {
            report(&format!("wget: {e}"));
            FAILURE
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn main(argc: c_int, argv: *const *const c_char) -> c_int {
    run(&meokit::sys::args(argc, argv))
}
