//! The only place that talks to Monocypher (third_party/monocypher, 4.x API). Everything `unsafe` about
//! the cryptography is in this file; the rest of the crate uses the safe functions below.

use alloc::vec::Vec;
use core::ffi::{c_int, c_void};

#[repr(C)]
struct Argon2Config {
    algorithm: u32,
    nb_blocks: u32,
    nb_passes: u32,
    nb_lanes: u32,
}

#[repr(C)]
struct Argon2Inputs {
    pass: *const u8,
    salt: *const u8,
    pass_size: u32,
    salt_size: u32,
}

#[repr(C)]
struct Argon2Extras {
    key: *const u8,
    ad: *const u8,
    key_size: u32,
    ad_size: u32,
}

const CRYPTO_ARGON2_ID: u32 = 2;

extern "C" {
    fn crypto_argon2(hash: *mut u8, hash_size: u32, work_area: *mut c_void, config: Argon2Config, inputs: Argon2Inputs, extras: Argon2Extras);
    fn crypto_aead_lock(cipher: *mut u8, mac: *mut u8, key: *const u8, nonce: *const u8, ad: *const u8, ad_size: usize, plain: *const u8, text_size: usize);
    fn crypto_aead_unlock(plain: *mut u8, mac: *const u8, key: *const u8, nonce: *const u8, ad: *const u8, ad_size: usize, cipher: *const u8, text_size: usize) -> c_int;
    fn crypto_wipe(secret: *mut c_void, size: usize);
}

pub const KEY_LEN: usize = 32;
pub const NONCE_LEN: usize = 24;
pub const MAC_LEN: usize = 16;

/// Overwrite memory so that the compiler cannot optimize the write away.
pub fn wipe(buf: &mut [u8]) {
    unsafe { crypto_wipe(buf.as_mut_ptr() as *mut c_void, buf.len()) }
}

/// Bytes that are wiped when dropped. The buffer is allocated once and never grows, so no copy of the
/// content is left behind by a reallocation.
pub struct Secret(Vec<u8>);

impl Secret {
    pub fn zeroed(len: usize) -> Secret {
        Secret(alloc::vec![0u8; len])
    }
    pub fn with_capacity(cap: usize) -> Secret {
        Secret(Vec::with_capacity(cap))
    }
    pub fn from_slice(data: &[u8]) -> Secret {
        let mut s = Secret::with_capacity(data.len());
        s.0.extend_from_slice(data);
        s
    }
    /// Append without ever reallocating: panics if the capacity given at creation is exceeded.
    pub fn push(&mut self, data: &[u8]) {
        assert!(self.0.len() + data.len() <= self.0.capacity(), "Secret would reallocate");
        self.0.extend_from_slice(data);
    }
    pub fn as_bytes(&self) -> &[u8] {
        &self.0
    }
    pub fn as_mut_bytes(&mut self) -> &mut [u8] {
        &mut self.0
    }
    pub fn as_str(&self) -> &str {
        core::str::from_utf8(&self.0).unwrap_or("")
    }
    pub fn len(&self) -> usize {
        self.0.len()
    }
    pub fn is_empty(&self) -> bool {
        self.0.is_empty()
    }
}

impl Drop for Secret {
    fn drop(&mut self) {
        // wipe the whole allocation, not only the used part
        unsafe { crypto_wipe(self.0.as_mut_ptr() as *mut c_void, self.0.capacity()) }
    }
}

/// Argon2id. `blocks` is the memory cost in KiB. `key` and `ad` are Argon2's optional inputs (empty for
/// the vault; used by the RFC 9106 test vector). None if the work area cannot be allocated.
pub fn argon2id(password: &[u8], salt: &[u8], blocks: u32, passes: u32, lanes: u32, key: &[u8], ad: &[u8], out_len: usize) -> Option<Secret> {
    let words = blocks as usize * 128; // one block = 1024 bytes = 128 u64
    // allocated last, so that freeing it leaves nothing above it and the heap can give the memory back
    let mut out = Secret::zeroed(out_len);
    let mut work: Vec<u64> = Vec::new();
    work.try_reserve_exact(words).ok()?;
    unsafe {
        crypto_argon2(
            out.0.as_mut_ptr(),
            out_len as u32,
            work.as_mut_ptr() as *mut c_void,
            Argon2Config { algorithm: CRYPTO_ARGON2_ID, nb_blocks: blocks, nb_passes: passes, nb_lanes: lanes },
            Argon2Inputs { pass: password.as_ptr(), salt: salt.as_ptr(), pass_size: password.len() as u32, salt_size: salt.len() as u32 },
            Argon2Extras { key: key.as_ptr(), ad: ad.as_ptr(), key_size: key.len() as u32, ad_size: ad.len() as u32 },
        );
        crypto_wipe(work.as_mut_ptr() as *mut c_void, words * 8);
    }
    Some(out)
}

/// XChaCha20-Poly1305: encrypt `plain`, return (ciphertext, tag).
pub fn seal(key: &[u8], nonce: &[u8; NONCE_LEN], ad: &[u8], plain: &[u8]) -> (Vec<u8>, [u8; MAC_LEN]) {
    assert_eq!(key.len(), KEY_LEN);
    let mut ct = alloc::vec![0u8; plain.len()];
    let mut mac = [0u8; MAC_LEN];
    unsafe { crypto_aead_lock(ct.as_mut_ptr(), mac.as_mut_ptr(), key.as_ptr(), nonce.as_ptr(), ad.as_ptr(), ad.len(), plain.as_ptr(), plain.len()) }
    (ct, mac)
}

/// XChaCha20-Poly1305: check the tag (constant time) and decrypt. None if anything was altered.
pub fn open(key: &[u8], nonce: &[u8; NONCE_LEN], mac: &[u8; MAC_LEN], ad: &[u8], ct: &[u8]) -> Option<Secret> {
    assert_eq!(key.len(), KEY_LEN);
    let mut plain = Secret::zeroed(ct.len());
    let r = unsafe { crypto_aead_unlock(plain.0.as_mut_ptr(), mac.as_ptr(), key.as_ptr(), nonce.as_ptr(), ad.as_ptr(), ad.len(), ct.as_ptr(), ct.len()) };
    if r == 0 {
        Some(plain)
    } else {
        None
    }
}
