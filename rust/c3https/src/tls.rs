//! TLS client sessions (rustls) over any [`Stream`].

use super::{ca, entropy, trusted_now, CertError, Error, Result, Stream};
use alloc::format;
use alloc::string::String;
use alloc::sync::Arc;
use alloc::vec::Vec;
use rustls::client::UnbufferedClientConnection;
use rustls::pki_types::{ServerName, UnixTime};
use rustls::unbuffered::{ConnectionState, EncodeError, EncryptError, UnbufferedStatus};
use rustls::ClientConfig;

/// Certificate dates are checked against the system clock; without a believable clock the handshake fails.
#[derive(Debug)]
struct Clock;

impl rustls::time_provider::TimeProvider for Clock {
    fn current_time(&self) -> Option<UnixTime> {
        trusted_now().map(|t| UnixTime::since_unix_epoch(core::time::Duration::from_secs(t as u64)))
    }
}

/// Client certificates are not supported, so no private key can be loaded (and the signing code
/// stays out of the image).
#[derive(Debug)]
struct NoClientKeys;

impl rustls::crypto::KeyProvider for NoClientKeys {
    fn load_private_key(
        &self,
        _key: rustls::pki_types::PrivateKeyDer<'static>,
    ) -> core::result::Result<Arc<dyn rustls::sign::SigningKey>, rustls::Error> {
        Err(rustls::Error::General(String::from("client certificates are not supported")))
    }
}

/// Settings shared by any number of TLS sessions: the trusted roots, protocol versions (TLS 1.3
/// and 1.2) and the ALPN protocols to offer. Create one per app and reuse it.
#[derive(Clone)]
pub struct TlsConfig {
    inner: Arc<ClientConfig>,
    bundle: ca::BundleInfo,
}

impl TlsConfig {
    /// Load the system's root CA bundle. No ALPN.
    pub fn new() -> Result<TlsConfig> {
        Self::with_alpn(&[])
    }

    /// As [`TlsConfig::new`], offering these ALPN protocols (for example `&[b"http/1.1"]`).
    pub fn with_alpn(protocols: &[&[u8]]) -> Result<TlsConfig> {
        let (roots, bundle) = ca::load()?;
        // Deprecated by rustls only because ring has no post-quantum key exchange (docs/network/https-design.md).
        #[allow(deprecated)]
        let mut provider = rustls::crypto::ring::default_provider();
        provider.key_provider = &NoClientKeys;
        let provider = Arc::new(provider);
        let mut cfg = ClientConfig::builder_with_details(provider, Arc::new(Clock))
            .with_safe_default_protocol_versions()
            .map_err(tls_error)?
            .with_root_certificates(roots)
            .with_no_client_auth();
        cfg.alpn_protocols = protocols.iter().map(|p| p.to_vec()).collect();
        Ok(TlsConfig { inner: Arc::new(cfg), bundle })
    }

    /// The root CA bundle this configuration trusts.
    pub fn bundle(&self) -> ca::BundleInfo {
        self.bundle
    }
}

/// What was negotiated, for display.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TlsInfo {
    /// "TLSv1.3" or "TLSv1.2".
    pub version: &'static str,
    /// For example "TLS13_AES_128_GCM_SHA256".
    pub cipher_suite: String,
    /// The ALPN protocol the server chose, if any.
    pub alpn: Option<Vec<u8>>,
}

const RECORD_MAX: usize = 16384 + 2048 + 5;     // largest TLS record on the wire
const INCOMING_MAX: usize = 128 * 1024;         // a handshake message may span several records
const PLAIN_CHUNK: usize = 8192;                // application data per record when sending

#[derive(Clone, Copy, PartialEq)]
enum Goal<'a> {
    Handshake,
    Read,
    Write(&'a [u8]),
    Close,
}

/// A TLS session. The server's certificate chain, host name and validity dates have been verified
/// by the time [`TlsStream::connect`] returns.
pub struct TlsStream<S: Stream> {
    conn: UnbufferedClientConnection,
    sock: S,
    incoming: Vec<u8>,
    used: usize,
    outgoing: Vec<u8>,
    plain: Vec<u8>,
    plain_pos: usize,
    eof: bool,
    closed: bool,
}

impl<S: Stream> TlsStream<S> {
    /// Run the handshake over `sock`. `host` is checked against the certificate and sent as SNI
    /// (an IP address is checked too, without SNI).
    pub fn connect(config: &TlsConfig, host: &str, sock: S) -> Result<TlsStream<S>> {
        if !entropy::ready() {
            return Err(Error::NoEntropy);
        }
        if trusted_now().is_none() {
            return Err(Error::ClockNotSet);
        }
        let name = ServerName::try_from(String::from(host)).map_err(|_| Error::BadUrl)?;
        let conn = UnbufferedClientConnection::new(config.inner.clone(), name).map_err(tls_error)?;
        let mut s = TlsStream {
            conn,
            sock,
            incoming: alloc::vec![0; 4096],
            used: 0,
            outgoing: alloc::vec![0; 2048],
            plain: Vec::new(),
            plain_pos: 0,
            eof: false,
            closed: false,
        };
        s.drive(Goal::Handshake)?;
        Ok(s)
    }

    /// Protocol version, cipher suite and ALPN protocol of this session.
    pub fn info(&self) -> TlsInfo {
        TlsInfo {
            version: match self.conn.protocol_version() {
                Some(rustls::ProtocolVersion::TLSv1_3) => "TLSv1.3",
                Some(rustls::ProtocolVersion::TLSv1_2) => "TLSv1.2",
                _ => "?",
            },
            cipher_suite: self.conn.negotiated_cipher_suite().map(|c| format!("{:?}", c.suite())).unwrap_or_default(),
            alpn: self.conn.alpn_protocol().map(|p| p.to_vec()),
        }
    }

    /// The transport underneath.
    pub fn get_ref(&self) -> &S {
        &self.sock
    }

    /// Advance the session until `goal` is reached.
    fn drive(&mut self, goal: Goal<'_>) -> Result<()> {
        loop {
            let UnbufferedStatus { mut discard, state } = self.conn.process_tls_records(&mut self.incoming[..self.used]);
            let mut need_read = false;
            let mut done = false;
            match state.map_err(tls_error)? {
                ConnectionState::EncodeTlsData(mut st) => {
                    let mut at = 0;
                    loop {
                        match st.encode(&mut self.outgoing[at..]) {
                            Ok(n) => {
                                at += n;
                                break;
                            }
                            Err(EncodeError::InsufficientSize(e)) => self.outgoing.resize(at + e.required_size, 0),
                            Err(e) => return Err(Error::Tls(format!("{}", e))),
                        }
                    }
                    self.sock.write(&self.outgoing[..at])?;
                }
                // everything was sent in the EncodeTlsData step already
                ConnectionState::TransmitTlsData(st) => st.done(),
                ConnectionState::BlockedHandshake => need_read = true,
                ConnectionState::WriteTraffic(mut wt) => match goal {
                    Goal::Handshake => done = true,
                    Goal::Read => need_read = true,
                    Goal::Write(data) => {
                        for chunk in data.chunks(PLAIN_CHUNK) {
                            let n = loop {
                                match wt.encrypt(chunk, &mut self.outgoing) {
                                    Ok(n) => break n,
                                    Err(EncryptError::InsufficientSize(e)) => self.outgoing.resize(e.required_size, 0),
                                    Err(e) => return Err(Error::Tls(format!("{}", e))),
                                }
                            };
                            self.sock.write(&self.outgoing[..n])?;
                        }
                        done = true;
                    }
                    Goal::Close => {
                        if let Ok(n) = wt.queue_close_notify(&mut self.outgoing) {
                            let _ = self.sock.write(&self.outgoing[..n]);
                        }
                        done = true;
                    }
                },
                ConnectionState::ReadTraffic(mut rt) => {
                    while let Some(rec) = rt.next_record() {
                        let rec = rec.map_err(tls_error)?;
                        discard += rec.discard;
                        self.plain.extend_from_slice(rec.payload);
                    }
                    done = goal == Goal::Read;
                }
                ConnectionState::PeerClosed | ConnectionState::Closed => {
                    self.eof = true;
                    done = true;
                }
                _ => return Err(Error::Tls(String::from("unexpected connection state"))),
            }
            if discard != 0 {
                self.incoming.copy_within(discard..self.used, 0);
                self.used -= discard;
            }
            if done {
                return Ok(());
            }
            if need_read {
                // Closing only sends: after a handshake that failed, waiting here for a server that says
                // nothing would take another whole read timeout.
                if goal == Goal::Close {
                    return Ok(());
                }
                if self.used == self.incoming.len() {
                    if self.used >= INCOMING_MAX {
                        return Err(Error::Tls(String::from("handshake message too large")));
                    }
                    self.incoming.resize((self.used * 2).clamp(RECORD_MAX, INCOMING_MAX), 0);
                }
                let n = self.sock.read(&mut self.incoming[self.used..])?;
                if n == 0 {
                    // the TCP connection ended without a TLS closing alert: data may have been cut off
                    return Err(Error::Closed);
                }
                self.used += n;
            }
        }
    }
}

impl<S: Stream> Stream for TlsStream<S> {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize> {
        if self.plain_pos == self.plain.len() {
            self.plain.clear();
            self.plain_pos = 0;
            if self.eof || buf.is_empty() {
                return Ok(0);
            }
            self.drive(Goal::Read)?;
        }
        let n = buf.len().min(self.plain.len() - self.plain_pos);
        buf[..n].copy_from_slice(&self.plain[self.plain_pos..self.plain_pos + n]);
        self.plain_pos += n;
        Ok(n)
    }

    fn write(&mut self, buf: &[u8]) -> Result<()> {
        if self.closed || self.eof {
            return Err(Error::Closed);
        }
        if buf.is_empty() {
            return Ok(());
        }
        self.drive(Goal::Write(buf))
    }

    /// Send the TLS closing alert (once).
    fn shutdown(&mut self) {
        if !self.closed {
            self.closed = true;
            if !self.eof {
                let _ = self.drive(Goal::Close);
            }
        }
    }
}

impl<S: Stream> Drop for TlsStream<S> {
    fn drop(&mut self) {
        self.shutdown();
    }
}

fn tls_error(e: rustls::Error) -> Error {
    use rustls::CertificateError as C;
    match e {
        rustls::Error::InvalidCertificate(c) => Error::Certificate(match c {
            C::Expired | C::ExpiredContext { .. } => CertError::Expired,
            C::NotValidYet | C::NotValidYetContext { .. } => CertError::NotYetValid,
            C::NotValidForName | C::NotValidForNameContext { .. } => CertError::WrongHost,
            C::UnknownIssuer => CertError::UnknownIssuer,
            C::BadSignature => CertError::BadSignature,
            C::InvalidPurpose | C::InvalidPurposeContext { .. } => CertError::WrongPurpose,
            // Deprecated, but still a variant of the enum: keep it mapped like its successors.
            #[allow(deprecated)]
            C::UnsupportedSignatureAlgorithm
            | C::UnsupportedSignatureAlgorithmContext { .. }
            | C::UnsupportedSignatureAlgorithmForPublicKeyContext { .. } => CertError::UnsupportedAlgorithm,
            _ => CertError::Invalid,
        }),
        rustls::Error::FailedToGetCurrentTime => Error::ClockNotSet,
        rustls::Error::FailedToGetRandomBytes => Error::NoEntropy,
        rustls::Error::AlertReceived(a) => Error::Tls(format!("server sent alert {:?}", a)),
        other => Error::Tls(format!("{:?}", other)),
    }
}
