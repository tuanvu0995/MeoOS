//! HTTP/1.1 requests for `http://` and `https://` URLs: the client, its settings and redirects.
//! One request per connection (`Connection: close`), no compression, no cookies.

use super::{Error, Response, Result, Stream, TlsConfig, TlsInfo, TlsStream, Url};
use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::cell::RefCell;
use meokit::net::{self, TcpStream};

/// A request. Start with [`Request::get`] or [`Request::new`] and add headers and a body as needed.
pub struct Request<'a> {
    /// "GET", "HEAD", "POST", "PUT" or any other method name.
    pub method: &'a str,
    pub url: &'a str,
    /// Extra headers. `Host`, `Connection`, `User-Agent` and `Accept` given here replace the client's own;
    /// `Content-Length` and `Transfer-Encoding` cannot be given.
    pub headers: Vec<(&'a str, &'a str)>,
    /// Sent with its length. Held in memory by the caller.
    pub body: &'a [u8],
}

impl<'a> Request<'a> {
    pub fn new(method: &'a str, url: &'a str) -> Request<'a> {
        Request { method, url, headers: Vec::new(), body: &[] }
    }

    pub fn get(url: &'a str) -> Request<'a> {
        Request::new("GET", url)
    }

    pub fn header(mut self, name: &'a str, value: &'a str) -> Request<'a> {
        self.headers.push((name, value));
        self
    }

    pub fn body(mut self, body: &'a [u8]) -> Request<'a> {
        self.body = body;
        self
    }
}

/// Sends requests. Holds the TLS configuration (root CAs), which is loaded at the first `https` request and
/// reused after that, so keep one client for the life of the program.
pub struct Client {
    /// Longest wait for the TCP connection to open, in milliseconds. Default 15000; 0 leaves it to the TCP
    /// stack's own limit (about 36 s), which also bounds any larger value. Name resolution is not covered.
    pub connect_timeout_ms: u32,
    /// Longest wait for one read or write on the open connection, in milliseconds. Default 15000; 0 waits
    /// forever.
    pub read_timeout_ms: u32,
    /// Redirects followed before giving up with [`Error::TooManyRedirects`]. Default 5; 0 returns the
    /// redirect response itself.
    pub max_redirects: u32,
    /// Value of the `User-Agent` header.
    pub user_agent: String,
    tls: RefCell<Option<TlsConfig>>,
}

impl Default for Client {
    fn default() -> Self {
        Self::new()
    }
}

/// Request headers that carry credentials: not sent on to another server after a redirect.
const CREDENTIAL_HEADERS: [&str; 3] = ["authorization", "cookie", "proxy-authorization"];

/// What one hop of a redirect chain sends.
struct Hop<'a, 'r> {
    url: &'r Url,
    method: &'a str,
    body: &'a [u8],
    /// A redirect turned the request into a GET: the body and the headers that describe it are gone.
    body_dropped: bool,
    /// A redirect led to another server.
    moved: bool,
}

impl Client {
    pub fn new() -> Client {
        Client {
            connect_timeout_ms: 15_000,
            read_timeout_ms: 15_000,
            max_redirects: 5,
            user_agent: String::from("MeoOS"),
            tls: RefCell::new(None),
        }
    }

    pub fn get(&self, url: &str) -> Result<Response> {
        self.send(&Request::get(url))
    }

    /// Send a request and read the response headers; the body is then read from the [`Response`].
    ///
    /// Redirects (301, 302, 303, 307, 308) are followed: 303 (except for HEAD), and 301 or 302 after a POST,
    /// continue as GET without the body. A redirect from `https` to `http` is refused. A redirect to another
    /// server does not carry `Authorization`, `Cookie`, `Proxy-Authorization` or a caller's `Host`.
    pub fn send(&self, req: &Request<'_>) -> Result<Response> {
        check(req)?;
        let first = Url::parse(req.url)?;
        let mut url = first.clone();
        let (mut method, mut body) = (req.method, req.body);
        let (mut body_dropped, mut moved) = (false, false);
        let mut hops = 0;
        loop {
            let hop = Hop { url: &url, method, body, body_dropped, moved };
            let mut resp = self.send_once(&hop, &req.headers)?;
            if self.max_redirects == 0 || !matches!(resp.status, 301 | 302 | 303 | 307 | 308) {
                return Ok(resp);
            }
            let Some(location) = resp.header("location") else {
                return Ok(resp);
            };
            if hops == self.max_redirects {
                return Err(Error::TooManyRedirects);
            }
            hops += 1;
            let next = url.join(location)?;
            if url.https && !next.https {
                return Err(Error::InsecureRedirect);
            }
            let to_get = (resp.status == 303 && method != "HEAD") || (matches!(resp.status, 301 | 302) && method == "POST");
            if to_get {
                (method, body, body_dropped) = ("GET", &[], true);
            }
            moved |= !first.same_origin(&next);
            resp.close();
            url = next;
        }
    }

    fn tls_config(&self) -> Result<TlsConfig> {
        let mut slot = self.tls.borrow_mut();
        if let Some(config) = slot.as_ref() {
            return Ok(config.clone());
        }
        let config = TlsConfig::with_alpn(&[b"http/1.1"])?;
        *slot = Some(config.clone());
        Ok(config)
    }

    fn connect(&self, url: &Url) -> Result<TcpStream> {
        let ip = net::lookup(&url.host)?;
        let tcp = TcpStream::connect_timeout(ip, url.port, self.connect_timeout_ms).map_err(|e| match e {
            net::NetError::Timeout => Error::ConnectTimeout,
            e => Error::from(e),
        })?;
        tcp.set_timeout(self.read_timeout_ms);
        Ok(tcp)
    }

    fn send_once(&self, hop: &Hop<'_, '_>, headers: &[(&str, &str)]) -> Result<Response> {
        // before connecting, so that a missing bundle is reported without a connection
        let config = if hop.url.https { Some(self.tls_config()?) } else { None };
        let tcp = self.connect(hop.url)?;
        let (mut stream, tls): (Box<dyn Stream>, Option<TlsInfo>) = match config {
            Some(config) => {
                let t = TlsStream::connect(&config, &hop.url.host, tcp)?;
                let info = t.info();
                (Box::new(t), Some(info))
            }
            None => (Box::new(tcp), None),
        };
        let mut out = self.head(hop, headers).into_bytes();
        if hop.body.len() <= 4096 {
            out.extend_from_slice(hop.body);
            stream.write(&out)?;
        } else {
            stream.write(&out)?;
            stream.write(hop.body)?;
        }
        Response::read_head(stream, tls, hop.url.clone(), hop.method == "HEAD")
    }

    /// The request line and headers, with the empty line that ends them.
    fn head(&self, hop: &Hop<'_, '_>, headers: &[(&str, &str)]) -> String {
        let has = |name: &str| headers.iter().any(|(n, _)| n.eq_ignore_ascii_case(name));
        let mut head = format!("{} {} HTTP/1.1\r\n", hop.method, hop.url.path);
        if hop.moved || !has("host") {
            head += &format!("Host: {}\r\n", hop.url.authority());
        }
        if !has("connection") {
            head += "Connection: close\r\n";
        }
        if !has("user-agent") {
            head += &format!("User-Agent: {}\r\n", self.user_agent);
        }
        if !has("accept") {
            head += "Accept: */*\r\n";
        }
        for (n, v) in headers {
            let is = |name: &str| n.eq_ignore_ascii_case(name);
            let secret = hop.moved && (is("host") || CREDENTIAL_HEADERS.iter().any(|c| is(c)));
            if secret || (hop.body_dropped && is("content-type")) {
                continue;
            }
            head += &format!("{}: {}\r\n", n, v);
        }
        if !hop.body.is_empty() || hop.method == "POST" || hop.method == "PUT" {
            head += &format!("Content-Length: {}\r\n", hop.body.len());
        }
        head + "\r\n"
    }
}

/// Refuse a method or header that would break the framing of the request.
fn check(req: &Request<'_>) -> Result<()> {
    let token = |s: &str| !s.is_empty() && s.bytes().all(|c| c > b' ' && c < 0x7f && c != b':');
    if !token(req.method) {
        return Err(Error::Http("invalid request method"));
    }
    for (n, v) in &req.headers {
        let framing = n.eq_ignore_ascii_case("content-length") || n.eq_ignore_ascii_case("transfer-encoding");
        if !token(n) || framing || v.bytes().any(|c| c == b'\r' || c == b'\n' || c == 0) {
            return Err(Error::Http("invalid request header"));
        }
    }
    Ok(())
}
