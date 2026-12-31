//! One error type for everything in `https`.

use alloc::string::String;
use core::fmt;

pub type Result<T> = core::result::Result<T, Error>;

/// Why the server's certificate was refused.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[non_exhaustive]
pub enum CertError {
    /// Past its "not after" date.
    Expired,
    /// Before its "not before" date.
    NotYetValid,
    /// Valid, but not for the host name that was asked for.
    WrongHost,
    /// Not signed by a root in the system's CA bundle (includes self-signed certificates).
    UnknownIssuer,
    /// A signature in the chain does not verify.
    BadSignature,
    /// Issued for something else than identifying a server.
    WrongPurpose,
    /// Signed with an algorithm or key type that is not supported.
    UnsupportedAlgorithm,
    /// Malformed, revoked or otherwise unusable.
    Invalid,
}

#[derive(Clone, Debug, PartialEq, Eq)]
#[non_exhaustive]
pub enum Error {
    /// The URL cannot be parsed.
    BadUrl,
    /// The URL scheme is neither `http` nor `https`.
    UnsupportedScheme,
    /// The host name does not resolve.
    Dns,
    /// The program may not use the network (its permissions, or the user's).
    Denied,
    /// The TCP connection could not be opened.
    Connect,
    /// The connection was not open within `Client::connect_timeout_ms`.
    ConnectTimeout,
    /// Nothing arrived, or nothing could be sent, within the read timeout.
    Timeout,
    /// Another socket error; the value is the kernel's errno.
    Io(i32),
    /// The connection ended in the middle of the data (for TLS: without the closing alert).
    Closed,
    /// The system clock is not set (or is earlier than the system image was built), so certificate
    /// dates cannot be checked. Set it (`ntpdate`) first.
    ClockNotSet,
    /// The kernel random number generator has no hardware entropy: TLS is refused.
    NoEntropy,
    /// The root CA bundle is missing or damaged.
    NoRoots,
    /// The server's certificate was refused.
    Certificate(CertError),
    /// Any other TLS failure (protocol error, alert from the server, no common cipher suite, ...).
    Tls(String),
    /// The HTTP response is malformed or uses something this client does not support.
    Http(&'static str),
    /// More redirects than the client allows.
    TooManyRedirects,
    /// An `https` page redirected to `http`.
    InsecureRedirect,
    /// The response is larger than the limit the caller gave.
    TooLarge,
    /// A download was answered with this status instead of the file.
    Status(u16),
    /// The file of a download could not be written; the value is the file system's error code.
    File(i32),
    /// The progress callback of a download asked to stop.
    Aborted,
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let s = match self {
            Error::BadUrl => "bad URL",
            Error::UnsupportedScheme => "unsupported URL scheme (only http and https)",
            Error::Dns => "unable to resolve the host name",
            Error::Denied => "no permission to use the network",
            Error::Connect => "cannot connect",
            Error::ConnectTimeout => "timed out while connecting",
            Error::Timeout => "timed out",
            Error::Io(e) => return write!(f, "network error {}", e),
            Error::Closed => "connection closed unexpectedly",
            Error::ClockNotSet => "the clock is not set or is wrong, certificates cannot be checked (run ntpdate)",
            Error::NoEntropy => "no secure random numbers available, TLS refused",
            Error::NoRoots => "the root CA bundle is missing or damaged",
            Error::Certificate(c) => match c {
                CertError::Expired => "certificate has expired",
                CertError::NotYetValid => "certificate is not valid yet",
                CertError::WrongHost => "certificate is not valid for this host name",
                CertError::UnknownIssuer => "certificate is not signed by a trusted authority",
                CertError::BadSignature => "certificate signature is wrong",
                CertError::WrongPurpose => "certificate is not meant for a server",
                CertError::UnsupportedAlgorithm => "certificate uses an unsupported signature algorithm",
                CertError::Invalid => "certificate is invalid",
            },
            Error::Tls(s) => return write!(f, "TLS error: {}", s),
            Error::Http(s) => return write!(f, "bad HTTP response: {}", s),
            Error::TooManyRedirects => "too many redirects",
            Error::InsecureRedirect => "refused a redirect from https to http",
            Error::TooLarge => "response too large",
            Error::Status(s) => return write!(f, "server returned status {}", s),
            Error::File(e) => return write!(f, "cannot write the file: {}", meokit::fs::Error(*e).message()),
            Error::Aborted => "stopped",
        };
        f.write_str(s)
    }
}

impl From<meokit::net::NetError> for Error {
    fn from(e: meokit::net::NetError) -> Error {
        use meokit::net::NetError as N;
        match e {
            N::Resolve => Error::Dns,
            N::NoSocket | N::Connect => Error::Connect,
            N::Timeout => Error::Timeout,
            N::PortInUse => Error::Io(98),        // EADDRINUSE: a client asks for no port of its own
            N::Io(1 | 13) => Error::Denied,         // EPERM, EACCES
            N::Io(e) => Error::Io(e),
        }
    }
}

impl From<meokit::fs::Error> for Error {
    fn from(e: meokit::fs::Error) -> Error {
        Error::File(e.0)
    }
}
