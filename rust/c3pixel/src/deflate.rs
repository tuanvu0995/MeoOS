//! A small DEFLATE compressor (RFC 1951) in a zlib wrapper (RFC 1950), written for PNG.
//!
//! One block with the fixed Huffman codes; matches are found greedily through hash chains over the usual
//! 32 KiB window. Fixed codes keep the code small (no code-length tables to build) and cost little on screen
//! content, where almost all of the gain comes from long matches. Dynamic Huffman codes would make photos
//! noticeably smaller and are the first thing to add if that matters (docs/apps/capture-design.md, "PNG").
//!
//! The input is streamed: `write` as often as needed, then `finish`. Memory: two tables of 32768 `u32`
//! (256 KiB) plus a sliding buffer of at most about 130 KiB, whatever the size of the input.
//! Limit: 4 GiB of input (positions are kept as `u32`).

use alloc::vec;
use alloc::vec::Vec;

const WINDOW: usize = 32768; // how far back a match may reach (bytes)
const MIN_MATCH: usize = 3;
const MAX_MATCH: usize = 258;
const HASH_SIZE: usize = 1 << 15;
const CHAIN: usize = 16; // earlier positions tried per match: speed against size
const FAR: usize = 4096; // a 3-byte match farther back than this costs more than three literals
const SLIDE_AT: usize = 3 * WINDOW; // buffered bytes at which the oldest ones are dropped

const LEN_BASE: [u16; 29] =
    [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258];
const LEN_EXTRA: [u8; 29] = [0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0];
const DIST_BASE: [u16; 30] = [
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
    8193, 12289, 16385, 24577,
];
const DIST_EXTRA: [u8; 30] =
    [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13];

/// Huffman codes are sent most significant bit first, everything else least significant first.
const fn reverse(code: u32, len: u32) -> u32 {
    let mut out = 0;
    let mut i = 0;
    while i < len {
        out = (out << 1) | ((code >> i) & 1);
        i += 1;
    }
    out
}

/// The fixed literal/length code of RFC 1951 section 3.2.6, already bit-reversed: (code, length in bits).
const FIXED: [(u16, u8); 288] = {
    let mut t = [(0u16, 0u8); 288];
    let mut s = 0;
    while s < 288 {
        let (code, len) = if s < 144 {
            (0x30 + s, 8)
        } else if s < 256 {
            (0x190 + s - 144, 9)
        } else if s < 280 {
            (s - 256, 7)
        } else {
            (0xC0 + s - 280, 8)
        };
        t[s] = (reverse(code as u32, len) as u16, len as u8);
        s += 1;
    }
    t
};

/// Match length (3 to 258) to its index in LEN_BASE.
const LEN_INDEX: [u8; MAX_MATCH + 1] = {
    let mut t = [0u8; MAX_MATCH + 1];
    let mut len = MIN_MATCH;
    while len <= MAX_MATCH {
        let mut i = 28;
        while LEN_BASE[i] as usize > len {
            i -= 1;
        }
        t[len] = i as u8;
        len += 1;
    }
    t
};

/// Streaming zlib compressor. The compressed bytes are appended to the `out` passed to each call, which
/// must be the same vector every time.
pub struct Deflater {
    buf: Vec<u8>,   // the input from absolute position `base` on: history, then bytes not yet encoded
    base: usize,    // absolute position of buf[0]
    pos: usize,     // absolute position of the next byte to encode
    head: Vec<u32>, // hash -> last position with that hash, plus 1 (0 = none)
    prev: Vec<u32>, // position modulo WINDOW -> the position before it with the same hash, plus 1
    acc: u64,       // bits not yet written
    nbits: u32,
    adler_a: u32,
    adler_b: u32,
    started: bool,
}

impl Default for Deflater {
    fn default() -> Self {
        Self::new()
    }
}

impl Deflater {
    pub fn new() -> Deflater {
        Deflater {
            buf: Vec::new(),
            base: 0,
            pos: 0,
            head: vec![0; HASH_SIZE],
            prev: vec![0; WINDOW],
            acc: 0,
            nbits: 0,
            adler_a: 1,
            adler_b: 0,
            started: false,
        }
    }

    /// Compress `data`. Output may lag behind the input until `finish`.
    pub fn write(&mut self, data: &[u8], out: &mut Vec<u8>) {
        self.start(out);
        for part in data.chunks(WINDOW) {
            self.adler(part);
            self.buf.extend_from_slice(part);
            self.run(out, false);
            if self.buf.len() >= SLIDE_AT {
                let drop = (self.pos - self.base).saturating_sub(WINDOW);
                self.buf.drain(..drop);
                self.base += drop;
            }
        }
    }

    /// Write everything still buffered and the end of the stream.
    pub fn finish(mut self, out: &mut Vec<u8>) {
        self.start(out);
        self.run(out, true);
        self.symbol(out, 256);
        if self.nbits > 0 {
            out.push(self.acc as u8);
        }
        out.extend_from_slice(&((self.adler_b << 16) | self.adler_a).to_be_bytes());
    }

    fn start(&mut self, out: &mut Vec<u8>) {
        if !self.started {
            self.started = true;
            out.extend_from_slice(&[0x78, 0x01]); // zlib: deflate, 32 KiB window, fastest level
            self.bits(out, 0b011, 3); // last block, fixed Huffman codes
        }
    }

    fn adler(&mut self, data: &[u8]) {
        for part in data.chunks(5552) {
            for b in part {
                self.adler_a += u32::from(*b);
                self.adler_b += self.adler_a;
            }
            self.adler_a %= 65521;
            self.adler_b %= 65521;
        }
    }

    fn bits(&mut self, out: &mut Vec<u8>, value: u32, count: u32) {
        self.acc |= u64::from(value) << self.nbits;
        self.nbits += count;
        while self.nbits >= 8 {
            out.push(self.acc as u8);
            self.acc >>= 8;
            self.nbits -= 8;
        }
    }

    fn symbol(&mut self, out: &mut Vec<u8>, sym: usize) {
        let (code, len) = FIXED[sym];
        self.bits(out, u32::from(code), u32::from(len));
    }

    fn hash(&self, at: usize) -> usize {
        let b = &self.buf[at..at + MIN_MATCH];
        ((usize::from(b[0]) << 10) ^ (usize::from(b[1]) << 5) ^ usize::from(b[2])) & (HASH_SIZE - 1)
    }

    /// Remember absolute position `p` for later matches (skipped when fewer than 3 bytes follow it).
    fn insert(&mut self, p: usize) {
        let at = p - self.base;
        if at + MIN_MATCH <= self.buf.len() {
            let h = self.hash(at);
            self.prev[p % WINDOW] = self.head[h];
            self.head[h] = p as u32 + 1;
        }
    }

    /// The longest earlier copy of the bytes at `pos`: (length, distance), length 0 when there is none.
    fn longest_match(&self) -> (usize, usize) {
        let at = self.pos - self.base;
        let max = (self.buf.len() - at).min(MAX_MATCH);
        if max < MIN_MATCH {
            return (0, 0);
        }
        let (mut best, mut best_dist) = (0, 0);
        let mut cand = self.head[self.hash(at)] as usize;
        for _ in 0..CHAIN {
            if cand == 0 {
                break;
            }
            let c = cand - 1;
            if c >= self.pos || self.pos - c > WINDOW {
                break; // a stale entry: older than the window
            }
            let from = c - self.base;
            let mut len = 0;
            while len < max && self.buf[from + len] == self.buf[at + len] {
                len += 1;
            }
            if len > best {
                best = len;
                best_dist = self.pos - c;
                if len == max {
                    break;
                }
            }
            let next = self.prev[c % WINDOW] as usize;
            if next > c {
                break; // the slot was reused by a newer position
            }
            cand = next;
        }
        if best < MIN_MATCH || (best == MIN_MATCH && best_dist > FAR) {
            (0, 0)
        } else {
            (best, best_dist)
        }
    }

    /// Encode buffered bytes. Unless `last`, stop while a full-length match can still be seen ahead.
    fn run(&mut self, out: &mut Vec<u8>, last: bool) {
        let end = self.base + self.buf.len();
        let limit = if last { end } else { end.saturating_sub(MAX_MATCH + MIN_MATCH) };
        while self.pos < limit {
            let (len, dist) = self.longest_match();
            if len == 0 {
                let byte = self.buf[self.pos - self.base];
                self.symbol(out, usize::from(byte));
                self.insert(self.pos);
                self.pos += 1;
                continue;
            }
            let li = usize::from(LEN_INDEX[len]);
            self.symbol(out, 257 + li);
            self.bits(out, (len - usize::from(LEN_BASE[li])) as u32, u32::from(LEN_EXTRA[li]));
            let mut di = 29;
            while usize::from(DIST_BASE[di]) > dist {
                di -= 1;
            }
            self.bits(out, reverse(di as u32, 5), 5);
            self.bits(out, (dist - usize::from(DIST_BASE[di])) as u32, u32::from(DIST_EXTRA[di]));
            for p in self.pos..self.pos + len {
                self.insert(p);
            }
            self.pos += len;
        }
    }
}

/// Compress `data` into a new zlib stream.
pub fn compress(data: &[u8]) -> Vec<u8> {
    let mut out = Vec::new();
    let mut d = Deflater::new();
    d.write(data, &mut out);
    d.finish(&mut out);
    out
}

/// A decoder for exactly what this module writes (zlib wrapper, stored and fixed-Huffman blocks), so that
/// tests here and in `png` can check the output bit by bit. Not built into the library.
#[cfg(test)]
pub(crate) mod testing {
    use super::*;

    struct Bits<'a> {
        data: &'a [u8],
        bit: usize,
    }

    impl Bits<'_> {
        fn one(&mut self) -> u32 {
            let v = (self.data[self.bit / 8] >> (self.bit % 8)) & 1;
            self.bit += 1;
            u32::from(v)
        }
        fn lsb(&mut self, n: u32) -> u32 {
            (0..n).fold(0, |v, i| v | (self.one() << i))
        }
        fn msb(&mut self, n: u32) -> u32 {
            (0..n).fold(0, |v, _| (v << 1) | self.one())
        }
        fn fixed_symbol(&mut self) -> usize {
            let mut code = self.msb(7);
            if code <= 0x17 {
                return 256 + code as usize;
            }
            code = (code << 1) | self.one();
            if (0x30..=0xBF).contains(&code) {
                return (code - 0x30) as usize;
            }
            if (0xC0..=0xC7).contains(&code) {
                return 280 + (code - 0xC0) as usize;
            }
            code = (code << 1) | self.one();
            assert!((0x190..=0x1FF).contains(&code), "bad fixed code {code:#x}");
            144 + (code - 0x190) as usize
        }
    }

    pub(crate) fn adler32(data: &[u8]) -> u32 {
        let (mut a, mut b) = (1u32, 0u32);
        for byte in data {
            a = (a + u32::from(*byte)) % 65521;
            b = (b + a) % 65521;
        }
        (b << 16) | a
    }

    /// Decode a zlib stream, checking the header, every code and the Adler-32 at the end.
    pub(crate) fn inflate(z: &[u8]) -> Vec<u8> {
        assert_eq!(z[0] & 0x0F, 8, "method");
        assert_eq!((u32::from(z[0]) * 256 + u32::from(z[1])) % 31, 0, "header check");
        assert_eq!(z[1] & 0x20, 0, "no preset dictionary");
        let mut r = Bits { data: &z[2..z.len() - 4], bit: 0 };
        let mut out: Vec<u8> = Vec::new();
        loop {
            let last = r.one();
            match r.lsb(2) {
                0 => {
                    r.bit = (r.bit + 7) & !7;
                    let len = r.lsb(16) as usize;
                    assert_eq!(r.lsb(16) as usize, !len & 0xFFFF);
                    out.extend_from_slice(&r.data[r.bit / 8..r.bit / 8 + len]);
                    r.bit += len * 8;
                }
                1 => loop {
                    let sym = r.fixed_symbol();
                    if sym < 256 {
                        out.push(sym as u8);
                    } else if sym == 256 {
                        break;
                    } else {
                        let li = sym - 257;
                        assert!(li < 29, "length symbol {sym}");
                        let len = usize::from(LEN_BASE[li]) + r.lsb(u32::from(LEN_EXTRA[li])) as usize;
                        let di = r.msb(5) as usize;
                        assert!(di < 30, "distance symbol {di}");
                        let dist = usize::from(DIST_BASE[di]) + r.lsb(u32::from(DIST_EXTRA[di])) as usize;
                        assert!(dist <= out.len(), "distance {dist} before the start");
                        for _ in 0..len {
                            out.push(out[out.len() - dist]);
                        }
                    }
                },
                t => panic!("block type {t} is not written by this compressor"),
            }
            if last == 1 {
                break;
            }
        }
        assert!(r.bit.div_ceil(8) == r.data.len(), "bytes left after the last block");
        let sum = u32::from_be_bytes(z[z.len() - 4..].try_into().unwrap());
        assert_eq!(sum, adler32(&out), "adler32");
        out
    }

    /// Repeatable pseudo-random bytes for tests.
    pub(crate) fn noise(n: usize, mut seed: u32) -> Vec<u8> {
        (0..n)
            .map(|_| {
                seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
                (seed >> 24) as u8
            })
            .collect()
    }
}

#[cfg(test)]
mod tests {
    use super::testing::{inflate, noise};
    use super::*;

    fn round_trip(data: &[u8]) -> usize {
        let z = compress(data);
        assert_eq!(inflate(&z), data);
        z.len()
    }

    #[test]
    fn known_streams() {
        // Checked against zlib: the empty stream, and "a" as one fixed-code literal.
        assert_eq!(compress(b""), [0x78, 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01]);
        assert_eq!(compress(b"a"), [0x78, 0x01, 0x4B, 0x04, 0x00, 0x00, 0x62, 0x00, 0x62]);
    }

    #[test]
    fn short_inputs() {
        for n in 0..=20 {
            round_trip(&noise(n, 7));
            round_trip(&vec![b'x'; n]);
        }
        round_trip(b"abcabcabcabcabcabc hello hello hello");
    }

    #[test]
    fn every_byte_value_and_every_match_length() {
        let all: Vec<u8> = (0..=255).collect();
        round_trip(&all);
        // A run of n equal bytes after a different byte gives a match of each length up to 258.
        let mut data = Vec::new();
        for n in 1..=300usize {
            data.push((n % 251) as u8);
            data.extend(core::iter::repeat_n(0xAA, n));
            data.push(0x55);
        }
        round_trip(&data);
    }

    #[test]
    fn long_runs_compress_far() {
        let size = round_trip(&vec![0u8; 1_000_000]);
        assert!(size < 8_000, "{size} bytes for a megabyte of zeros");
    }

    #[test]
    fn matches_at_every_distance_class() {
        // The same 64 noise bytes repeated with gaps that grow up to and past the window.
        let stamp = noise(64, 3);
        let mut data = Vec::new();
        for (seed, gap) in [0usize, 1, 5, 30, 200, 1000, 4000, 9000, 20000, 32768 - 64, 32768, 40000].iter().enumerate() {
            data.extend_from_slice(&stamp);
            data.extend(noise(*gap, 100 + seed as u32));
        }
        data.extend_from_slice(&stamp);
        round_trip(&data);
    }

    #[test]
    fn noise_grows_by_at_most_an_eighth() {
        let data = noise(300_000, 42);
        let size = round_trip(&data);
        assert!(size <= data.len() + data.len() / 8 + 16, "{size}");
    }

    #[test]
    fn streaming_gives_the_same_bytes_as_one_write() {
        let mut data = noise(50_000, 9);
        data.extend(vec![7u8; 120_000]);
        data.extend(noise(50_000, 9));
        data.extend((0..200_000u32).map(|i| (i / 300) as u8));
        let whole = compress(&data);
        for step in [1usize, 7, 3841, 32768, 100_000] {
            let mut out = Vec::new();
            let mut d = Deflater::new();
            for part in data.chunks(step) {
                d.write(part, &mut out);
            }
            d.finish(&mut out);
            assert!(out == whole, "step {step}");
        }
        assert_eq!(inflate(&whole), data);
    }

    #[test]
    fn the_buffer_stays_small() {
        let mut out = Vec::new();
        let mut d = Deflater::new();
        let row = noise(4000, 1);
        for _ in 0..2000 {
            d.write(&row, &mut out);
            assert!(d.buf.len() < SLIDE_AT + WINDOW, "{}", d.buf.len());
        }
        d.finish(&mut out);
        assert_eq!(inflate(&out).len(), 8_000_000);
    }
}
