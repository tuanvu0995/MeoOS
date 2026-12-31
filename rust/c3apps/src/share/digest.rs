//! HTTP Digest authentication (RFC 2617/7616, MD5 and qop=auth: what Finder, Explorer and browsers speak), the
//! count of nonce uses that refuses a request heard again, and the delay after wrong passwords. Basic
//! authentication is never offered or accepted. Tested on the host by `tools/test_share.rs`.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

pub type Md5 = fn(&[u8]) -> String;

const NONCES: usize = 32;
const NONCE_MS: u64 = 60 * 60 * 1000;
const PEERS: usize = 32;
/// Wrong answers from one address before it has to wait.
const FREE_TRIES: u32 = 5;
const WAIT_MAX_MS: u64 = 60 * 1000;

struct Nonce {
    value: String,
    born: u64,
    /// The highest count seen, and which of the 64 below it were.
    top: u32,
    seen: u64,
}

struct Peer {
    addr: [u8; 4],
    fails: u32,
    until: u64,
}

#[derive(Default)]
pub struct Guard {
    nonces: Vec<Nonce>,
    peers: Vec<Peer>,
}

#[derive(Debug, PartialEq)]
pub enum Verdict {
    Granted,
    /// No sound answer: send the challenge. `stale`: the nonce is old, the password was not judged.
    Challenge { stale: bool },
    /// Too many wrong passwords from this address: come back in this many seconds.
    Wait(u64),
}

/// The fields of an `Authorization: Digest` header.
fn fields(header: &str) -> Option<Vec<(String, String)>> {
    let mut rest = header.strip_prefix("Digest ")?.trim_start();
    let mut out = Vec::new();
    while !rest.is_empty() && out.len() < 16 {
        let (name, after) = rest.split_once('=')?;
        let (value, after) = match after.strip_prefix('"') {
            Some(q) => {
                let (v, a) = q.split_once('"')?;
                (v, a.trim_start().strip_prefix(',').unwrap_or(a))
            }
            None => after.split_once(',').unwrap_or((after, "")),
        };
        out.push((name.trim().to_ascii_lowercase(), String::from(value.trim())));
        rest = after.trim_start();
    }
    Some(out)
}

impl Guard {
    /// A nonce for a challenge, from 16 random bytes.
    pub fn issue(&mut self, random: [u8; 16], now: u64) -> String {
        let value: String = random.iter().map(|b| format!("{:02x}", b)).collect();
        if self.nonces.len() == NONCES {
            self.nonces.remove(0);
        }
        self.nonces.push(Nonce { value: value.clone(), born: now, top: 0, seen: 0 });
        value
    }

    /// Judges the `Authorization` header of a request against the share's `user`, `realm` and hash.
    #[allow(clippy::too_many_arguments)]
    pub fn check(
        &mut self,
        md5: Md5,
        header: Option<&str>,
        method: &str,
        target: &str,
        (user, realm, hash): (&str, &str, &str),
        addr: [u8; 4],
        now: u64,
    ) -> Verdict {
        let challenge = Verdict::Challenge { stale: false };
        if let Some(p) = self.peers.iter().find(|p| p.addr == addr && p.until > now) {
            return Verdict::Wait((p.until - now).div_ceil(1000));
        }
        let Some(f) = header.and_then(fields) else { return challenge };
        let get = |n: &str| f.iter().find(|(k, _)| k == n).map(|(_, v)| v.as_str()).unwrap_or("");
        let (nonce, nc, cnonce, response) = (get("nonce"), get("nc"), get("cnonce"), get("response"));
        if get("qop") != "auth" || get("realm") != realm || get("uri") != target || nc.len() != 8 {
            return challenge;
        }
        let Ok(count) = u32::from_str_radix(nc, 16) else { return challenge };
        let ha2 = md5(format!("{}:{}", method, target).as_bytes());
        let want = md5(format!("{}:{}:{}:{}:auth:{}", hash, nonce, nc, cnonce, ha2).as_bytes());
        let right = get("username") == user && same(want.as_bytes(), response.as_bytes());
        let at = self.nonces.iter().position(|n| n.value == nonce && now.saturating_sub(n.born) < NONCE_MS);
        let Some(at) = at else { return Verdict::Challenge { stale: right } };
        if !right {
            self.fail(addr, now);
            return challenge;
        }
        let n = &mut self.nonces[at];
        if count == 0 {
            return challenge;
        }
        if count > n.top {
            let step = count - n.top;
            n.seen = if step >= 64 { 0 } else { n.seen << step } | 1;
            n.top = count;
        } else {
            let back = n.top - count;
            if back >= 64 || n.seen & (1 << back) != 0 {
                return challenge; // heard before: somebody is saying it again
            }
            n.seen |= 1 << back;
        }
        self.peers.retain(|p| p.addr != addr);
        Verdict::Granted
    }

    fn fail(&mut self, addr: [u8; 4], now: u64) {
        let at = match self.peers.iter().position(|p| p.addr == addr) {
            Some(i) => i,
            None => {
                if self.peers.len() == PEERS {
                    self.peers.remove(0);
                }
                self.peers.push(Peer { addr, fails: 0, until: 0 });
                self.peers.len() - 1
            }
        };
        let p = &mut self.peers[at];
        p.fails = p.fails.saturating_add(1);
        if p.fails >= FREE_TRIES {
            p.until = now + (1000u64 << (p.fails - FREE_TRIES).min(6)).min(WAIT_MAX_MS);
        }
    }
}

/// Equal, in a time that does not say how much of it was.
fn same(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len() && a.iter().zip(b).fold(0, |d, (x, y)| d | (x ^ y)) == 0
}

pub fn challenge(realm: &str, nonce: &str, stale: bool) -> String {
    let mut s = format!("Digest realm=\"{}\", qop=\"auth\", algorithm=MD5, nonce=\"{}\"", realm, nonce);
    if stale {
        s.push_str(", stale=true");
    }
    s
}
