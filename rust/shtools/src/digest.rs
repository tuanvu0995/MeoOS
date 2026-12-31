//! md5sum, sha256sum and base64.

use crate::{args, Run, Stream};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

#[derive(Clone, Copy, PartialEq)]
pub enum Kind {
    Md5,
    Sha256,
}

const SHA_K: [u32; 64] = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
    0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
    0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
    0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2,
];

const MD5_SHIFT: [u32; 16] = [7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21];

/// floor(abs(sin(i + 1)) * 2^32)
const MD5_K: [u32; 64] = [
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8,
    0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340,
    0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87,
    0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
    0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039,
    0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92,
    0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb,
    0xeb86d391,
];

pub struct Hasher {
    kind: Kind,
    state: [u32; 8],
    block: [u8; 64],
    filled: usize,
    length: u64,
}

impl Hasher {
    pub fn new(kind: Kind) -> Hasher {
        let state = match kind {
            Kind::Md5 => [0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0, 0, 0, 0],
            Kind::Sha256 => {
                [0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19]
            }
        };
        Hasher { kind, state, block: [0; 64], filled: 0, length: 0 }
    }

    fn compress(&mut self) {
        match self.kind {
            Kind::Md5 => md5_block(&mut self.state, &self.block),
            Kind::Sha256 => sha256_block(&mut self.state, &self.block),
        }
    }

    pub fn update(&mut self, mut data: &[u8]) {
        self.length += data.len() as u64;
        while !data.is_empty() {
            let n = data.len().min(64 - self.filled);
            self.block[self.filled..self.filled + n].copy_from_slice(&data[..n]);
            self.filled += n;
            data = &data[n..];
            if self.filled == 64 {
                self.compress();
                self.filled = 0;
            }
        }
    }

    /// The digest as hexadecimal text.
    pub fn finish(mut self) -> String {
        let bits = self.length * 8;
        self.update(&[0x80]);
        while self.filled != 56 {
            self.update(&[0]);
        }
        let tail = if self.kind == Kind::Md5 { bits.to_le_bytes() } else { bits.to_be_bytes() };
        self.block[56..].copy_from_slice(&tail);
        self.compress();
        let words = if self.kind == Kind::Md5 { 4 } else { 8 };
        let mut text = String::new();
        for word in &self.state[..words] {
            let bytes = if self.kind == Kind::Md5 { word.to_le_bytes() } else { word.to_be_bytes() };
            for b in bytes {
                text += &format!("{b:02x}");
            }
        }
        text
    }
}

fn md5_block(state: &mut [u32; 8], block: &[u8; 64]) {
    let m: [u32; 16] = core::array::from_fn(|i| u32::from_le_bytes(core::array::from_fn(|j| block[4 * i + j])));
    let [mut a, mut b, mut c, mut d] = [state[0], state[1], state[2], state[3]];
    for i in 0..64 {
        let (f, g) = match i / 16 {
            0 => ((b & c) | (!b & d), i),
            1 => ((d & b) | (!d & c), (5 * i + 1) % 16),
            2 => (b ^ c ^ d, (3 * i + 5) % 16),
            _ => (c ^ (b | !d), (7 * i) % 16),
        };
        let sum = a.wrapping_add(f).wrapping_add(MD5_K[i]).wrapping_add(m[g]);
        (a, d, c) = (d, c, b);
        b = b.wrapping_add(sum.rotate_left(MD5_SHIFT[(i / 16) * 4 + i % 4]));
    }
    for (s, v) in state.iter_mut().zip([a, b, c, d]) {
        *s = s.wrapping_add(v);
    }
}

fn sha256_block(state: &mut [u32; 8], block: &[u8; 64]) {
    let mut w = [0u32; 64];
    for i in 0..64 {
        w[i] = if i < 16 {
            u32::from_be_bytes(core::array::from_fn(|j| block[4 * i + j]))
        } else {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i - 16].wrapping_add(s0).wrapping_add(w[i - 7]).wrapping_add(s1)
        };
    }
    let mut v = *state;
    for i in 0..64 {
        let [a, b, c, d, e, f, g, h] = v;
        let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
        let t1 = h.wrapping_add(s1).wrapping_add((e & f) ^ (!e & g)).wrapping_add(SHA_K[i]).wrapping_add(w[i]);
        let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
        let t2 = s0.wrapping_add((a & b) ^ (a & c) ^ (b & c));
        v = [t1.wrapping_add(t2), a, b, c, d.wrapping_add(t1), e, f, g];
    }
    for (s, v) in state.iter_mut().zip(v) {
        *s = s.wrapping_add(v);
    }
}

fn digest_of(stream: &mut dyn Stream, kind: Kind) -> crate::Result<String> {
    let mut hasher = Hasher::new(kind);
    let mut chunk = alloc::vec![0u8; 64 * 1024];
    loop {
        let n = stream.read(&mut chunk)?;
        if n == 0 {
            return Ok(hasher.finish());
        }
        hasher.update(&chunk[..n]);
    }
}

/// `md5sum` and `sha256sum [-c] [file...]`
pub fn sum(run: &mut Run, args: &[String], kind: Kind) -> i32 {
    let options = match args::parse(args, "cbt", "") {
        Ok(o) => o,
        Err(e) => {
            run.warn(&e);
            return 2;
        }
    };
    let mut files = options.operands.clone();
    if files.is_empty() {
        files.push(String::from("-"));
    }
    let mut status = 0;
    for file in &files {
        let ok = if options.has('c') { check(run, file, kind) } else { print_one(run, file, kind) };
        if !ok {
            status = 1;
        }
    }
    status
}

fn print_one(run: &mut Run, file: &str, kind: Kind) -> bool {
    match run.input(file).and_then(|mut s| digest_of(s.as_mut(), kind)) {
        Ok(digest) => {
            run.print(format!("{digest}  {file}\n").as_bytes());
            true
        }
        Err(e) => {
            run.warn(&format!("{file}: {}", e.0));
            false
        }
    }
}

/// Verify the files listed in `list` (`digest  name` lines).
fn check(run: &mut Run, list: &str, kind: Kind) -> bool {
    let text = match run.read_all(list) {
        Ok(t) => t,
        Err(e) => {
            run.warn(&format!("{list}: {}", e.0));
            return false;
        }
    };
    let width = if kind == Kind::Md5 { 32 } else { 64 };
    let (mut bad, mut seen) = (0, 0);
    for line in String::from_utf8_lossy(&text).lines() {
        let Some((want, name)) = line.split_once(' ') else { continue };
        if want.len() != width || !want.bytes().all(|b| b.is_ascii_hexdigit()) {
            continue;
        }
        let name = name.strip_prefix([' ', '*']).unwrap_or(name);
        seen += 1;
        let got = run.input(name).and_then(|mut s| digest_of(s.as_mut(), kind));
        let ok = got.as_ref().is_ok_and(|g| g.eq_ignore_ascii_case(want));
        if !ok {
            bad += 1;
        }
        let verdict = if ok { "OK" } else if got.is_err() { "FAILED open or read" } else { "FAILED" };
        run.print(format!("{name}: {verdict}\n").as_bytes());
    }
    if seen == 0 {
        run.warn(&format!("{list}: no checksum lines found"));
    } else if bad > 0 {
        run.warn(&format!("WARNING: {bad} computed checksums did NOT match"));
    }
    seen > 0 && bad == 0
}

const ALPHABET: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/// `base64 [-d] [-i] [-w cols] [file]`
pub fn base64(run: &mut Run, args: &[String]) -> i32 {
    let options = match args::parse(args, "di", "w") {
        Ok(o) if o.operands.len() <= 1 => o,
        Ok(_) => {
            run.warn("usage: base64 [-d] [-i] [-w cols] [file]");
            return 2;
        }
        Err(e) => {
            run.warn(&e);
            return 2;
        }
    };
    let Ok(wrap) = options.value('w').map_or(Ok(76), str::parse::<usize>) else {
        run.warn("invalid wrap size");
        return 2;
    };
    let file = options.operands.first().map_or("-", String::as_str);
    let mut stream = match run.input(file) {
        Ok(s) => s,
        Err(e) => {
            run.warn(&format!("{file}: {}", e.0));
            return 1;
        }
    };
    let mut chunk = alloc::vec![0u8; 48 * 1024];
    let mut pending: Vec<u8> = Vec::new(); // input that does not fill a group yet
    let mut column = 0;
    let decode = options.has('d');
    let mut ended = false; // the padding of the last group was seen
    loop {
        let n = match stream.read(&mut chunk) {
            Ok(n) => n,
            Err(e) => {
                run.warn(&format!("{file}: {}", e.0));
                return 1;
            }
        };
        if decode {
            for &b in &chunk[..n] {
                if b == b'\n' || b == b'\r' {
                    continue;
                }
                if !(ALPHABET.contains(&b) || b == b'=') {
                    if options.has('i') {
                        continue;
                    }
                    run.warn("invalid input");
                    return 1;
                }
                if ended {
                    run.warn("invalid input");
                    return 1;
                }
                pending.push(b);
                if pending.len() == 4 {
                    let pad = pending.iter().rev().take_while(|&&c| c == b'=').count();
                    if pad > 2 || pending[..4 - pad].contains(&b'=') {
                        run.warn("invalid input");
                        return 1;
                    }
                    let mut value = 0u32;
                    for &c in &pending {
                        value = value << 6 | ALPHABET.iter().position(|&a| a == c).unwrap_or(0) as u32;
                    }
                    run.print(&value.to_be_bytes()[1..4 - pad]);
                    ended = pad > 0;
                    pending.clear();
                }
            }
        } else {
            pending.extend_from_slice(&chunk[..n]);
            let whole = if n == 0 { pending.len() } else { pending.len() / 3 * 3 };
            for group in pending[..whole].chunks(3) {
                let mut bytes = [0u8; 3];
                bytes[..group.len()].copy_from_slice(group);
                let value = u32::from_be_bytes([0, bytes[0], bytes[1], bytes[2]]);
                for i in 0..4 {
                    let c = if i <= group.len() { ALPHABET[(value >> (18 - 6 * i)) as usize & 63] } else { b'=' };
                    run.print(&[c]);
                    column += 1;
                    if column == wrap {
                        run.print(b"\n");
                        column = 0;
                    }
                }
            }
            pending.drain(..whole);
        }
        if n == 0 {
            break;
        }
    }
    if decode && !pending.is_empty() {
        run.warn("invalid input");
        return 1;
    }
    if !decode && column > 0 && wrap > 0 {
        run.print(b"\n");
    }
    0
}
