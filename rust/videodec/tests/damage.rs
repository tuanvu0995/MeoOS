//! Damaged streams: no crash, no endless loop, no picture that claims more than it holds. A crash of the C code ends
//! the test program; docs/apps/video-decoding.md says how to run it with the address sanitizer.
//!
//!     VIDEODEC_FUZZ_SECONDS=600 cargo test --release --test damage -- --nocapture
mod common;

use c3video::Converter;
use common::{packets, CLIPS};
use std::time::{Duration, Instant};
use videodec::Decoder;

struct Random(u64);

impl Random {
    fn below(&mut self, n: usize) -> usize {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 16) as usize % n
    }
}

#[test]
fn damaged_streams() {
    let number = |name: &str| std::env::var(name).ok().and_then(|v| v.parse::<u64>().ok());
    let limit = Duration::from_secs(number("VIDEODEC_FUZZ_SECONDS").unwrap_or(2));
    let mut random = Random(number("VIDEODEC_FUZZ_SEED").unwrap_or(1).wrapping_mul(0x9E37_79B9_7F4A_7C15) | 1);
    let clips = CLIPS.map(|(codec, file)| (codec, packets(file)));
    let start = Instant::now();
    let (mut streams, mut pictures, mut errors) = (0u64, 0u64, 0u64);
    let mut converter = Converter::new();
    let mut screen = vec![0u32; 64 * 48];
    while start.elapsed() < limit {
        let (codec, packets) = &clips[random.below(clips.len())];
        // half of the streams with threads
        let mut decoder = Decoder::open_threaded(*codec, if streams % 2 == 0 { 1 } else { 4 }).unwrap();
        for packet in packets {
            let mut data = packet.data.clone();
            match random.below(8) {
                0..=2 => {
                    for _ in 0..=random.below(4) {
                        // most of the meaning is in the first bytes
                        let near = if random.below(2) == 0 { data.len().min(24) } else { data.len() };
                        let i = random.below(near);
                        data[i] ^= 1 << random.below(8);
                    }
                }
                3 => data.truncate(random.below(data.len())),
                4 => {
                    let other = &packets[random.below(packets.len())].data;
                    let cut = random.below(data.len());
                    data.truncate(cut);
                    data.extend_from_slice(&other[random.below(other.len())..]);
                }
                _ => {}
            }
            errors += u64::from(decoder.send(&data, packet.time).is_err());
            for calls in 0.. {
                assert!(calls < 1000, "{codec:?}: a packet without end");
                match decoder.next() {
                    Ok(Some(shown)) => {
                        pictures += 1;
                        assert!(converter.draw(&shown.picture, 0, &mut screen, 64, 64, 48));
                    }
                    Ok(None) => break,
                    Err(_) => errors += 1,
                }
            }
        }
        streams += 1;
    }
    println!("{streams} damaged streams, {pictures} pictures, {errors} errors");
    assert!(streams > 0 && errors > 0);
}
