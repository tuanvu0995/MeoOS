//! HTTPS for apps (docs/network/https.md).
//!
//! * [`Client`]: HTTP/1.1 client for `http://` and `https://` URLs, with downloads to a file.
//! * [`TlsStream`]: TLS 1.3 / 1.2 on top of any [`Stream`], with certificate verification against the
//!   system's root CA bundle ([`ca`]), host name and validity date checks, SNI and ALPN.
//!
//! There is no switch that turns certificate verification off.
//!
//! Everything goes through the system calls of the program that links this crate: sockets (and so the
//! network permission), the clock, the random number generator and reading the CA bundle file.
#![no_std]

extern crate alloc;

pub mod ca;
mod client;
mod download;
mod entropy;
mod error;
mod response;
mod tls;
mod url;

pub use client::{Client, Request};
pub use download::{Download, Progress};
pub use error::{CertError, Error, Result};
pub use response::Response;
pub use tls::{TlsConfig, TlsInfo, TlsStream};
pub use url::Url;

use meokit::net::TcpStream;

/// A byte stream in both directions: a TCP connection, a TLS session, or anything else a caller supplies.
pub trait Stream {
    /// Read up to `buf.len()` bytes. `Ok(0)` means the other side has finished sending.
    fn read(&mut self, buf: &mut [u8]) -> Result<usize>;
    /// Write all of `buf`.
    fn write(&mut self, buf: &[u8]) -> Result<()>;
    /// Tell the other side that nothing more will be sent. Errors are ignored.
    fn shutdown(&mut self);
}

impl Stream for TcpStream {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize> {
        Ok(TcpStream::read(self, buf)?)
    }
    fn write(&mut self, buf: &[u8]) -> Result<()> {
        Ok(self.write_all(buf)?)
    }
    fn shutdown(&mut self) {
        self.shutdown_write()
    }
}

impl<S: Stream + ?Sized> Stream for alloc::boxed::Box<S> {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize> {
        (**self).read(buf)
    }
    fn write(&mut self, buf: &[u8]) -> Result<()> {
        (**self).write(buf)
    }
    fn shutdown(&mut self) {
        (**self).shutdown()
    }
}

/// The time for certificate checks: `None` while the clock is not set, and also when it is earlier than
/// the built-in CA bundle was made, which cannot be right (NTP is not authenticated, and this at least
/// stops the clock from being pushed back to before the system image was built).
fn trusted_now() -> Option<u32> {
    let t = meokit::settings::now_utc();
    (t != 0 && t >= ca::builtin_date()).then_some(t)
}

/// True once the system clock is set to a believable time: certificate dates cannot be checked before that.
pub fn clock_is_set() -> bool {
    trusted_now().is_some()
}
