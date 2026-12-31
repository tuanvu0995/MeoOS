//! Damaged files must give an error or odd sound, never a panic, endless work or a huge allocation.
//!
//! A short run is part of `cargo test`. For a long one: `AUDIODEC_FUZZ_SECONDS=600 cargo test --release --test damage`.
//! A failure prints the file and the seed; `AUDIODEC_FUZZ_SEED=<seed>` starts there.
mod common;

use std::alloc::{GlobalAlloc, Layout, System};
use std::cell::Cell;
use std::time::{Duration, Instant};

use audiodec::{AudioFile, Codec, Decoder};
use common::*;

/// Largest memory use allowed for one of the small damaged files.
const MAX_BYTES: usize = 48 * 1024 * 1024;
const MAX_TIME: Duration = Duration::from_secs(5);

thread_local! {
    static NOW: Cell<usize> = const { Cell::new(0) };
    static PEAK: Cell<usize> = const { Cell::new(0) };
}

/// Counts the memory each thread holds, to find sizes that are taken from the file without a check.
struct Counting;

// SAFETY: every call goes to the system allocator unchanged
unsafe impl GlobalAlloc for Counting {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        let _ = NOW.try_with(|n| {
            n.set(n.get().wrapping_add(layout.size()));
            let _ = PEAK.try_with(|p| p.set(p.get().max(n.get())));
        });
        System.alloc(layout)
    }
    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        let _ = NOW.try_with(|n| n.set(n.get().saturating_sub(layout.size())));
        System.dealloc(ptr, layout)
    }
}

#[global_allocator]
static ALLOC: Counting = Counting;

struct Random(u64);

impl Random {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
    fn below(&mut self, n: usize) -> usize {
        (self.next() >> 8) as usize % n.max(1)
    }
}

fn damage(data: &mut Vec<u8>, r: &mut Random) {
    for _ in 0..1 + r.below(12) {
        // half of the hits go to the headers
        let range = if r.below(2) == 0 {
            600.min(data.len())
        } else {
            data.len()
        };
        let at = r.below(range);
        match r.below(6) {
            0 => data[at] = 0xff,
            1 => data[at] = 0,
            2 => data[at] ^= 1 << r.below(8),
            3 => data[at] = r.next() as u8,
            4 => {
                let end = (at + 1 + r.below(8)).min(data.len());
                data[at..end].fill(if r.below(2) == 0 { 0xff } else { 0 });
            }
            _ => {
                let end = (at + r.below(300)).min(data.len());
                let piece = data[at..end].to_vec();
                let to = r.below(data.len() - piece.len() + 1);
                data[to..to + piece.len()].copy_from_slice(&piece);
            }
        }
    }
    if r.below(6) == 0 {
        data.truncate(1 + r.below(data.len()));
    }
}

/// An Ogg page with a wrong checksum is dropped whole, so damage would never reach what is behind it.
fn repair_ogg(data: &mut [u8]) {
    let mut pos = 0;
    while data.len() >= pos + 27 && data[pos..].starts_with(b"OggS") {
        let segments = data[pos + 26] as usize;
        let Some(table) = data.get(pos + 27..pos + 27 + segments) else {
            return;
        };
        let end = pos + 27 + segments + table.iter().map(|&n| n as usize).sum::<usize>();
        if end > data.len() {
            return;
        }
        data[pos + 22..pos + 26].fill(0);
        let mut crc = 0u32;
        for &b in &data[pos..end] {
            crc ^= u32::from(b) << 24;
            for _ in 0..8 {
                crc = crc << 1 ^ if crc >> 31 == 1 { 0x04c1_1db7 } else { 0 };
            }
        }
        data[pos + 22..pos + 26].copy_from_slice(&crc.to_le_bytes());
        pos = end;
    }
}

/// Returns whether the file could be opened.
fn play(data: Vec<u8>, r: &mut Random) -> bool {
    let _ = audiodec::describe(Memory::new(data.clone()));
    let Ok(mut file) = AudioFile::open(Memory::new(data)) else {
        return false;
    };
    file.tags();
    let frames = file.info().frames.unwrap_or(100_000);
    file.info().duration_ms();
    for _ in 0..3 {
        while let Ok(Some(_)) = file.next_chunk() {}
        let _ = file.seek(r.next() % frames.saturating_add(10_000));
        for _ in 0..3 {
            let _ = file.next_chunk();
        }
        let _ = file.seek(if r.below(4) == 0 { r.next() } else { 0 });
    }
    true
}

fn run(names: &[&str]) {
    let seconds = std::env::var("AUDIODEC_FUZZ_SECONDS").ok().and_then(|s| s.parse().ok());
    let first = std::env::var("AUDIODEC_FUZZ_SEED")
        .ok()
        .and_then(|s| s.parse().ok())
        .unwrap_or(1u64);
    for name in names {
        let original = fixture(name);
        let (start, mut opened, mut slowest, mut most, mut count) = (Instant::now(), 0, Duration::ZERO, 0, 0u64);
        for seed in first.. {
            match seconds {
                Some(s) if start.elapsed() >= Duration::from_secs(s) => break,
                None if seed == first + 60 => break,
                _ => {}
            }
            let mut r = Random(seed.wrapping_mul(0x9e37_79b9_7f4a_7c15));
            let mut data = original.clone();
            damage(&mut data, &mut r);
            if original.starts_with(b"OggS") {
                repair_ogg(&mut data);
            }
            let (t, before) = (Instant::now(), NOW.get());
            PEAK.set(before);
            match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| play(data, &mut r))) {
                Ok(o) => opened += u64::from(o),
                Err(_) => panic!("{name}: panic with seed {seed}"),
            }
            let bytes = PEAK.get() - before;
            assert!(bytes <= MAX_BYTES, "{name}: {bytes} bytes of memory with seed {seed}");
            assert!(t.elapsed() <= MAX_TIME, "{name}: {:?} with seed {seed}", t.elapsed());
            slowest = slowest.max(t.elapsed());
            most = most.max(bytes);
            count += 1;
        }
        println!(
            "{name}: {count} files, {opened} opened, slowest {slowest:?}, most memory {} KB",
            most / 1024
        );
    }
}

#[test]
fn mp3() {
    run(&["tone.mp3", "vbr-mono.mp3"]);
}

#[test]
fn flac() {
    run(&["tone.flac", "tone24.flac"]);
}

#[test]
fn vorbis() {
    run(&["tone.ogg", "surround.ogg"]);
}

#[test]
fn opus() {
    run(&["tone.opus"]);
}

#[test]
fn wav() {
    run(&["alaw.wav", "tagged.wav"]);
}

/// Setup data and packets that no container has checked.
#[test]
fn packets() {
    let mut r = Random(77);
    let codecs = [Codec::Mp3, Codec::Flac, Codec::Vorbis, Codec::Opus];
    for _ in 0..3_000 {
        let codec = codecs[r.below(codecs.len())];
        let config: Vec<u8> = (0..r.below(60)).map(|_| r.next() as u8).collect();
        let channels = r.below(10) as u32;
        let Ok(mut decoder) = Decoder::open(codec, &config, [0, 1, 8_000, 44_100, u32::MAX][r.below(5)], channels)
        else {
            continue;
        };
        let mut out = Vec::new();
        for _ in 0..5 {
            let packet: Vec<u8> = (0..r.below(600)).map(|_| r.next() as u8).collect();
            let _ = decoder.decode(&packet, &mut out);
        }
        assert!(out.len() < 10_000_000);
    }
}
