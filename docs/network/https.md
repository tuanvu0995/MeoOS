# HTTPS

Outgoing HTTPS for Rust programs and for the shell's `wget`: TLS 1.3 and 1.2 with certificate verification.
Why it is built this way, the choice of libraries and the measurements are in
[https-design.md](https-design.md). Serving HTTPS from MeoOS is not supported.

What is always checked, with no way to switch it off:

* the certificate chain leads to a root in the system's CA bundle;
* the certificate is valid for the host name (or IP address) that was asked for;
* the validity dates, against the system clock. While the clock is not set, or is earlier than the built-in
  CA bundle was made, every HTTPS request is refused;
* random numbers come from the kernel generator only. While it has no hardware entropy, HTTPS is refused.

HTTPS is part of the program that uses it, so the program's own rights apply: an installed app needs the
network permission, and a user without network access gets `no permission to use the network`.

## Shell

    wget https://example.com/file.txt            save as file.txt
    wget https://example.com/ -O -               print
    wget https://example.com/a.bin -O /root/a    save under another name

`wget` follows up to 5 redirects and refuses one that leads from `https` to `http`. A file appears only when
it has arrived completely: a failed download leaves an existing file as it was. Exit status 0, 1 (failed),
2 (wrong usage). It has no resume, no progress display and no options for headers or methods.

ARM64 and amd64 have the same `wget` and `curl`.

## The `curl` command

`curl` is the same program as `wget`, called by another name (`aliases` in `proc/exec.c`).

    curl https://example.com/                    print
    curl -fsSL https://example.com/a -o a        follow redirects, fail on an error status, save
    curl -I https://example.com/                 the headers only
    curl -d name=value https://example.com/form  send a form (POST)

| Option | Does |
|---|---|
| `-o file`, `-O` | write to a file, or to one named as the last part of the URL |
| `-L` | follow redirects (at most 5); without it the redirect is the answer |
| `-X method`, `-H 'name: value'` | the method and extra headers |
| `-d data`, `--data-raw data` | the body, `POST` unless `-X` says otherwise; several are joined with `&`; `-d @file` reads a file and drops its line ends |
| `-I`, `-i` | the headers only (`HEAD`), or the headers before the body |
| `-s`, `-S`, `-f` | no messages; messages anyway; status 22 and no output for an answer of 400 or more |

The long names of these options work too. A URL without a scheme is `http`. A file appears only when the whole
answer has arrived. There is no `-k`: certificates are always checked. Not there: more than one URL, `-u`, `-A`,
`-w`, `-m`, uploads (`-T`, `-F`), cookies, proxies, a progress display.

Exit status: 0; 2 wrong usage; 3 bad URL; 6 name not resolved; 7 cannot connect; 22 (`-f`) error status; 23 cannot
write; 28 timed out; 47 redirects; 60 certificate; other numbers as in curl for other failures.

## Rust library (`c3https`)

A program that uses it is a crate of its own, built with the FP/SIMD registers, not one of the programs of
`c3apps`: the cryptography needs them ([rust-apps.md](../apps/rust-apps.md#an-app-in-a-crate-of-its-own)). Its
`Cargo.toml` needs the dependency and the patched `ring`, as `rust/wget` has them:

```toml
[dependencies]
c3https = { path = "../c3https" }

[patch.crates-io]
ring = { path = "../../third_party/ring" }
```

Apps made with the App SDK cannot use it yet (**Planned**).

```rust
use c3https::{CertError, Client, Error, Request};

let mut client = Client::new();                   // keep one for the life of the program
client.connect_timeout_ms = 5_000;
client.read_timeout_ms = 30_000;

let mut resp = client.get("https://example.com/api/items")?;
if resp.status == 200 {
    let body = resp.read_to_end(1 << 20)?;        // refuse more than 1 MB
}

// any method, extra headers, a body
let req = Request::new("PUT", "https://example.com/api/items/1")
    .header("Content-Type", "application/json")
    .header("Authorization", "Bearer ...")
    .body(b"{\"a\":1}");
let mut resp = client.send(&req)?;
let mut buf = [0u8; 2048];
loop {
    let n = resp.read(&mut buf)?;                 // the body as a stream
    if n == 0 { break; }
}

match client.get("https://expired.badssl.com/") {
    Err(Error::Certificate(CertError::Expired)) => { /* tell the user */ }
    Err(e) => { /* every error has a readable message: format!("{}", e) */ }
    Ok(_) => {}
}
```

### A resumable download

```rust
use c3https::{Client, Error, Progress, Request};

let client = Client::new();
let req = Request::get("https://example.com/disk.img");
let mut tries = 0;
let done = loop {
    let mut show = |p: Progress| {
        // p.done of p.total (None if the server did not say); return false to stop
        true
    };
    match client.download(&req, "/root/disk.img", true, &mut show) {
        Ok(done) => break done,
        // what has arrived stays in the file and the next attempt continues it
        Err(Error::Closed | Error::Timeout) if tries < 3 => tries += 1,
        Err(e) => return Err(e),
    }
};
// done.status 200, 206 or 416; done.bytes is the size of the file; done.resumed_from what was kept
```

### `Request`

`Request { method, url, headers: Vec<(&str, &str)>, body: &[u8] }`, built with `Request::get(url)` or
`Request::new(method, url)`, then `.header(name, value)` and `.body(bytes)`. The client adds `Host`,
`Connection: close`, `User-Agent` and `Accept` unless the request has them, and `Content-Length` for a body
(and for POST and PUT without one). A request with its own `Content-Length` or `Transfer-Encoding`, or with a
line break in a header, is refused. The body is held in memory: there is no streaming upload.

### `Client`

| Item | Meaning |
|---|---|
| `Client::new()` | A client. The CA bundle is loaded at the first `https` request and reused. |
| `connect_timeout_ms: u32` | Longest wait for the TCP connection. Default 15000; 0 leaves it to the TCP stack's own limit (about 36 s, [network.md](network.md)), which also bounds larger values. Name resolution has its own wait of a few seconds. |
| `read_timeout_ms: u32` | Longest wait for one read or write. Default 15000; 0 = forever. |
| `max_redirects: u32` | Default 5. 0 returns the redirect response itself (following off). |
| `user_agent: String` | Default `MeoOS`. |
| `get(url) -> Result<Response>` | GET. |
| `send(&Request) -> Result<Response>` | Any method. Returns once the response headers have arrived. |
| `download(&Request, path, resume, progress) -> Result<Download>` | The body into a file, see below. |

Redirects 301, 302, 303, 307 and 308 are followed. 303 (except for HEAD), and 301 or 302 after a POST,
continue as GET without the body. `https` to `http` is refused (`Error::InsecureRedirect`). A redirect to
another server (other host, port or scheme) does not carry `Authorization`, `Cookie`,
`Proxy-Authorization` or a `Host` given by the caller.

### `Response`

| Item | Meaning |
|---|---|
| `status: u16`, `version: String`, `reason: String` | The status line. Any status is `Ok`; only transport, TLS and protocol failures are errors. |
| `headers: Vec<(String, String)>` | In the order received, names as sent. `header(name) -> Option<&str>` finds the first one in any case. |
| `url: Url` | The URL that answered, after redirects. |
| `tls: Option<TlsInfo>` | `version` ("TLSv1.3"), `cipher_suite`, `alpn`; `None` for plain `http`. |
| `content_length() -> Option<u64>` | Bytes of body still to come, if announced. For HEAD it is 0: read the header. |
| `read(&mut [u8]) -> Result<usize>` | Next part of the body; 0 at the end. |
| `read_to_end(limit) -> Result<Vec<u8>>` | The whole body; `Error::TooLarge` beyond `limit` bytes. |

A body that ends before its announced length, or a TLS connection that is cut without the closing alert, is
`Error::Closed`, never a silent short read.

### Downloads

Only a 2xx answer is written; any other status is `Error::Status(code)` and the file is not touched.

| `resume` | The file |
|---|---|
| false | is written beside the target and renamed over it when complete; a failure leaves the target as it was |
| true | is written in place; a failure keeps what arrived, and the next call asks for the rest with `Range` |

With `resume`: 206 is appended (a range that does not start where the file ends is refused), 200 (the server
ignores `Range`) writes the file again from the start, 416 for a file that already has the server's size is
success. The client does not know whether the server's file changed between attempts: add an `If-Range`
header when the `ETag` is known, and compare a checksum where one is published.

`Download { status, bytes, resumed_from, url }`; `Progress { done, total: Option<u64> }`.

### Errors

`Error`: `BadUrl`, `UnsupportedScheme`, `Denied`, `Dns`, `Connect`, `ConnectTimeout`, `Timeout`, `Io(errno)`,
`Closed`, `ClockNotSet`, `NoEntropy`, `NoRoots`, `Certificate(CertError)`, `Tls(String)`, `Http(&str)`,
`TooManyRedirects`, `InsecureRedirect`, `TooLarge`, `Status(u16)`, `File(code)`, `Aborted`.

| `CertError` | Message |
|---|---|
| `Expired` | certificate has expired |
| `NotYetValid` | certificate is not valid yet |
| `WrongHost` | certificate is not valid for this host name |
| `UnknownIssuer` | certificate is not signed by a trusted authority (also self-signed) |
| `BadSignature` | certificate signature is wrong |
| `WrongPurpose` | certificate is not meant for a server |
| `UnsupportedAlgorithm` | certificate uses an unsupported signature algorithm |
| `Invalid` | certificate is invalid |

Both enums are `#[non_exhaustive]` and implement `Display`.

### TLS streams

For protocols other than HTTP/1.1:

```rust
use c3https::{Stream, TlsConfig, TlsStream};
use meokit::net::TcpStream;

let config = TlsConfig::with_alpn(&[b"h2", b"http/1.1"])?;   // or TlsConfig::new()
let tcp = TcpStream::connect("example.com", 443)?;
tcp.set_timeout(15_000);
let mut tls = TlsStream::connect(&config, "example.com", tcp)?;   // handshake and verification
tls.write(b"...")?;
let n = tls.read(&mut buf)?;                                 // 0 = closed cleanly by the server
tls.shutdown();                                              // the closing alert (also on drop)
```

| Item | Meaning |
|---|---|
| `trait Stream { read, write, shutdown }` | Any two-way byte stream. Implemented for `TcpStream`, `TlsStream<S>` and `Box<dyn Stream>`. `write` writes everything. |
| `TlsConfig::new()`, `TlsConfig::with_alpn(&[&[u8]])` | Trusted roots, TLS 1.3 and 1.2, ALPN offer. Cheap to clone. |
| `TlsConfig::bundle() -> ca::BundleInfo` | Which CA bundle is in use: `from_data_partition`, `date`, `roots`. |
| `TlsStream::connect(&TlsConfig, host, stream)` | `host` is verified against the certificate and sent as SNI. |
| `TlsStream::info() -> TlsInfo`, `get_ref() -> &S` | Session details; the transport underneath. |
| `clock_is_set() -> bool` | False while HTTPS would be refused because of the clock. |
| `Url::parse(&str)`, `.join(location)`, `Display` | `https`, `host`, `port`, `path`. No user names or passwords in URLs, no IPv6. |

## Root certificates

Which certificate authorities are trusted is data, not code:

| Bundle | Where | Writable |
|---|---|---|
| built in | `data/ca/roots.c3ca` in the source tree, linked into each program that uses `c3https` | no (system image) |
| update | `/etc/ssl/roots.c3ca` on the data partition | by root |
| PEM, for programs with their own TLS | `/etc/ssl/certs/ca-certificates.crt` on the data partition, written from the system image at boot | rewritten at every boot |

Both `c3https` bundles and the PEM file hold Mozilla's set. The source is `data/ca/cacert.pem` (the certificates
of the curl project's file, without its descriptions; 165 KB); `roots.c3ca` is made from it, and a build in which
the two differ fails.

The built-in bundle is Mozilla's root program as published by the curl project
(<https://curl.se/docs/caextract.html>): 113 roots, source data of 2026-12-03, 51 KB. For each root it holds
only the subject name, the public key and the name constraints.

The bundle on the data partition **replaces** the built-in one (it is not merged) when all of this holds: it
is intact (SHA-256 trailer), is a regular file that belongs to root and is not writable by group or others,
and its date is later than the built-in bundle's. Otherwise it is ignored. An OS update with a newer
built-in bundle therefore takes over from an older file on the data partition. A sandboxed app that may not
read `/etc` uses the built-in bundle.

Updating:

    tools/mkcabundle.py --fetch data/ca                   # on the build computer: new PEM and bundle, then rebuild
    tools/mkcabundle.py cacert.pem roots.c3ca             # or make a bundle from any PEM file of roots ...
    wget https://my.server/roots.c3ca -O /etc/ssl/roots.c3ca   # ... and install it on a running system (as root)

The file format is described at the top of `tools/mkcabundle.py`; `tools/mkcabundle.py --list file` prints a
bundle. A private CA is trusted by building a bundle from Mozilla's PEM file plus the private root. Whoever
can write `/etc/ssl/roots.c3ca` decides whom the system trusts: the file is not signed.

The `.c3ca` format is MeoOS's own and only `c3https` reads it. It keeps no certificates, so no PEM file can be
made from it.

### The PEM file

Programs built for other systems (GnuTLS in the web engine) read
`/etc/ssl/certs/ca-certificates.crt`. The image carries `data/ca/cacert.pem`, and at every boot, before anything
connects, `cacerts_init()` (`kernel/cacerts.c`) writes it to that path (root, mode 0644) unless the file there is
already the same. So it follows the running system through an update or a rollback, and **local changes are
lost at the next boot**. Every program may read it, sandboxed ones without a question
([sandbox-design.md](../security/sandbox-design.md#system-libraries)).

**The two can differ.** A newer `/etc/ssl/roots.c3ca` changes what `c3https` trusts, not the PEM file, which
stays the one of the system image until the system is updated. A private CA added that way is not trusted by
programs that read PEM. **Planned:** a way to add a private CA for both.

## Limits

* No revocation checking (no CRL, no OCSP): a revoked but unexpired certificate is accepted.
* No session resumption, client certificates, HTTP/2, proxy, compression or cookies; one request per
  connection. IPv4 only (the network stack's limit).
* Key exchange X25519, P-256, P-384; AES-GCM and ChaCha20-Poly1305 suites; RSA, ECDSA (P-256, P-384) and
  Ed25519 certificates. Servers that need anything older (TLS 1.0 or 1.1, RSA key exchange, CBC) fail with a
  TLS error.
* The TCP receive window of the network stack is 5.8 KB (`net/lwipopts.h`), which limits the speed of large
  downloads over long distances.
* The clock comes from the hardware clock at boot, then from NTP, which is not authenticated. An attacker on the path can move it forward, which
  makes requests fail; moving it back is limited to the date of the built-in CA bundle.
* The CA bundle records Mozilla's roots but not Mozilla's per-root "distrust after" dates.

## Tests

`python3 tools/https-test.py build-arm64`, or with `ARCH=amd64` for an amd64 build (needs no internet): local TLS servers with test certificates:
good and RSA certificates, wrong host, expired, not valid yet, self-signed, unknown CA, TLS 1.2 only, TLS 1.3
only, TLS 1.1 refused, a server that never answers, chunked bodies, redirects, a 512 KB download compared by SHA-256, failed downloads
that leave the file alone, clock not set / too early / far in the future, the rules for
`/etc/ssl/roots.c3ca`, no entropy device. Set `PORT=` to move the 12 TCP ports it uses (default 52900).
The test passed on 2026-12-25.

No command uses resume, request headers, methods other than GET or the connect timeout, so no test in the
tree covers them. They were checked once by hand on 2026-12-25 with a temporary program against a local
server (HEAD, POST, PUT, DELETE, redirects after POST, credential headers across servers, `max_redirects = 0`,
resume with 206, 416 and a server without ranges, the connect timeout, an unknown host). The progress values
and the permission refusal have not been checked.
