//! The root CA bundle: which certificate authorities the system trusts (docs/network/https.md).
//!
//! Every program that uses this crate carries a bundle (data/ca/roots.c3ca, read-only like the program).
//! A newer one may be installed on the data partition as [`USER_BUNDLE`]; it is used only if it is
//! intact, belongs to root, is writable by nobody else and is newer than the built-in one.
//! The format is described in tools/mkcabundle.py.

use super::{Error, Result};
use alloc::vec::Vec;
use meokit::fs;
use rustls::pki_types::{Der, TrustAnchor};
use rustls::RootCertStore;
use sha2::{Digest, Sha256};

/// Where an updated bundle goes on the data partition.
pub const USER_BUNDLE: &str = "/etc/ssl/roots.c3ca";
const USER_BUNDLE_MAX: usize = 512 * 1024;

static BUILTIN: &[u8] = include_bytes!("../../../data/ca/roots.c3ca");

/// What [`info`] reports about the bundle in use.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BundleInfo {
    /// True if the bundle from the data partition is in use, false for the built-in one.
    pub from_data_partition: bool,
    /// Date of the source data (UTC seconds since 1970).
    pub date: u32,
    /// Number of root certificates.
    pub roots: u32,
}

/// Check the header and the checksum; returns (date, count, entries).
fn check(b: &[u8]) -> Option<(u32, u32, &[u8])> {
    if b.len() < 48 || &b[..4] != b"C3CA" || b[4] != 1 {
        return None;
    }
    let (body, sum) = b.split_at(b.len() - 32);
    if Sha256::digest(body).as_slice() != sum {
        return None;
    }
    let date = u32::from_le_bytes([b[8], b[9], b[10], b[11]]);
    let count = u32::from_le_bytes([b[12], b[13], b[14], b[15]]);
    Some((date, count, &body[16..]))
}

/// Date of the bundle in the system image; the clock cannot truthfully be earlier than this.
pub fn builtin_date() -> u32 {
    check(BUILTIN).map(|(date, _, _)| date).unwrap_or(0)
}

fn anchors<'a>(count: u32, mut e: &'a [u8]) -> Option<Vec<TrustAnchor<'a>>> {
    let mut v = Vec::with_capacity(count as usize);
    for _ in 0..count {
        if e.len() < 6 {
            return None;
        }
        let n = |i: usize| u16::from_le_bytes([e[i], e[i + 1]]) as usize;
        let (a, b, c) = (n(0), n(2), n(4));
        e = &e[6..];
        if e.len() < a + b + c {
            return None;
        }
        v.push(TrustAnchor {
            subject: Der::from_slice(&e[..a]),
            subject_public_key_info: Der::from_slice(&e[a..a + b]),
            name_constraints: if c != 0 { Some(Der::from_slice(&e[a + b..a + b + c])) } else { None },
        });
        e = &e[a + b + c..];
    }
    if e.is_empty() && !v.is_empty() {
        Some(v)
    } else {
        None
    }
}

/// Read a whole file of at most `max` bytes, but only if it is a regular file that belongs to root and
/// nobody else may write. `None` for anything else (missing, too big, unsafe owner or mode, read error).
fn read_root_file(path: &str, max: usize) -> Option<Vec<u8>> {
    let m = fs::metadata(path).ok()?;
    if m.is_dir || m.is_device || m.uid != 0 || m.mode & 0o022 != 0 {
        return None;
    }
    fs::read_limited(path, max).ok()
}

fn user_bundle(builtin_date: u32) -> Option<Vec<u8>> {
    let file = read_root_file(USER_BUNDLE, USER_BUNDLE_MAX)?;
    let (date, _, _) = check(&file)?;
    if date > builtin_date {
        Some(file)
    } else {
        None
    }
}

/// The trusted roots: the bundle on the data partition if it is valid and newer, else the built-in one.
pub fn load() -> Result<(RootCertStore, BundleInfo)> {
    let (date, count, entries) = check(BUILTIN).ok_or(Error::NoRoots)?;
    if let Some(file) = user_bundle(date) {
        if let Some((d, c, e)) = check(&file) {
            if let Some(list) = anchors(c, e) {
                let roots = list.iter().map(|a| a.to_owned()).collect();
                return Ok((RootCertStore { roots }, BundleInfo { from_data_partition: true, date: d, roots: c }));
            }
        }
    }
    // the built-in bundle is used in place: no copy
    let roots = anchors(count, entries).ok_or(Error::NoRoots)?;
    Ok((RootCertStore { roots }, BundleInfo { from_data_partition: false, date, roots: count }))
}

/// Which bundle is in use.
pub fn info() -> Result<BundleInfo> {
    load().map(|(_, i)| i)
}
