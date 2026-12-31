//! Password generator: uniform choice from an alphabet, driven by the secure random source.

use crate::mono::Secret;
use crate::vault::{Error, Rng};
use alloc::vec::Vec;

#[derive(Clone, Copy)]
pub struct Charset {
    pub lower: bool,
    pub upper: bool,
    pub digits: bool,
    pub symbols: bool,
}

impl Charset {
    pub const ALL: Charset = Charset { lower: true, upper: true, digits: true, symbols: true };

    fn alphabet(&self) -> Vec<u8> {
        let mut a = Vec::new();
        if self.lower {
            a.extend_from_slice(b"abcdefghijklmnopqrstuvwxyz");
        }
        if self.upper {
            a.extend_from_slice(b"ABCDEFGHIJKLMNOPQRSTUVWXYZ");
        }
        if self.digits {
            a.extend_from_slice(b"0123456789");
        }
        if self.symbols {
            a.extend_from_slice(b"!#$%&*+-=?@^_~");
        }
        a
    }
}

/// `len` characters, each chosen uniformly (rejection sampling, so no modulo bias).
/// Error::Rng if the random source fails; Error::Format if the alphabet is empty or len is 0 or > 256.
pub fn generate_password(len: usize, set: Charset, rng: Rng) -> Result<Secret, Error> {
    let alphabet = set.alphabet();
    if alphabet.is_empty() || len == 0 || len > 256 {
        return Err(Error::Format);
    }
    let n = alphabet.len();
    let limit = 256 - 256 % n; // bytes >= limit are thrown away
    let mut out = Secret::with_capacity(len);
    let mut pool = Secret::zeroed(64);
    let mut draws = 0;
    while out.len() < len {
        if !rng(pool.as_mut_bytes()) {
            return Err(Error::Rng);
        }
        draws += 1;
        if draws > 1000 {
            return Err(Error::Rng); // a source that only returns rejected values is broken
        }
        for i in 0..pool.len() {
            let b = pool.as_bytes()[i] as usize;
            if b < limit && out.len() < len {
                out.push(&[alphabet[b % n]]);
            }
        }
    }
    Ok(out)
}
