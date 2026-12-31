mod common;

use c3container::Packet;
use c3video::{Picture, Plane, Samples};
use common::{packets, CLIPS};
use videodec::{Codec, Decoder, Error};

/// FNV-1a over the visible samples.
fn checksum(p: &Picture) -> u32 {
    let mut hash = 0x811C_9DC5u32;
    let mut add = |plane: &Plane, w: usize, h: usize| {
        for y in 0..h {
            for i in y * plane.stride..y * plane.stride + w {
                let v = match plane.samples {
                    Samples::Bits8(s) => u16::from(s[i]),
                    Samples::Wide(s, _) => s[i],
                };
                hash = (hash ^ u32::from(v)).wrapping_mul(0x0100_0193);
            }
        }
    };
    add(&p.luma, p.width, p.height);
    let (w, h) = p.chroma_size();
    p.chroma.iter().flatten().for_each(|c| add(c, w, h));
    hash
}

fn decode(decoder: &mut Decoder, packets: &[Packet]) -> Vec<(i64, u32)> {
    let mut shown = Vec::new();
    for p in packets {
        decoder.send(&p.data, p.time).unwrap();
        while let Some(s) = decoder.next().unwrap() {
            assert_eq!((s.picture.width, s.picture.height), (96, 64));
            assert!(s.picture.is_valid());
            shown.push((s.time, checksum(&s.picture)));
        }
    }
    shown
}

/// Every check runs without threads and with them.
const THREADS: [usize; 2] = [1, 4];

#[test]
fn pictures_are_right_and_in_order() {
    for threads in THREADS {
        // checksums of the last picture, from FFmpeg's output; tools/video-test.py compares whole clips with FFmpeg
        let last = [0xDC86_EF61, 0xE782_3A33, 0xA255_8C64, 0x14DD_6DB3, 0x60E5_6B21];
        for ((codec, file), last) in CLIPS.into_iter().zip(last) {
            let shown = decode(&mut Decoder::open_threaded(codec, threads).unwrap(), &packets(file));
            let times: Vec<i64> = shown.iter().map(|s| s.0).collect();
            assert_eq!(times, (0..12).map(|i| i * 100_000).collect::<Vec<_>>(), "{codec:?}");
            assert_eq!(shown[11].1, last, "{codec:?}");
        }
    }
}

#[test]
fn jumping_gives_the_same_pictures() {
    for threads in THREADS {
        for (codec, file) in CLIPS {
            let packets = packets(file);
            let key = packets.iter().rposition(|p| p.key).unwrap();
            assert!(key > 0);
            let mut decoder = Decoder::open_threaded(codec, threads).unwrap();
            let all = decode(&mut decoder, &packets);
            decoder.flush();
            let again = decode(&mut decoder, &packets[key..]);
            assert!(!again.is_empty() && all.ends_with(&again), "{codec:?}");
        }
    }
}

#[test]
fn a_bad_packet_does_not_end_the_film() {
    for threads in THREADS {
        for (codec, file) in CLIPS {
            let packets = packets(file);
            let key = packets.iter().rposition(|p| p.key).unwrap();
            let mut decoder = Decoder::open_threaded(codec, threads).unwrap();
            let all = decode(&mut decoder, &packets);
            assert_eq!(decoder.send(&[], 0), Err(Error::Damaged));
            let _ = decoder.send(&[0xFF; 100], 0);
            while !matches!(decoder.next(), Ok(None)) {}
            assert!(all.ends_with(&decode(&mut decoder, &packets[key..])), "{codec:?}");
        }
    }
}

#[test]
fn huge_pictures_are_refused() {
    // the header of a VP8 key frame of 16383 x 16383
    let packet = [0x10, 0x02, 0x00, 0x9D, 0x01, 0x2A, 0xFF, 0x3F, 0xFF, 0x3F, 0, 0, 0, 0, 0, 0];
    assert_eq!(Decoder::open(Codec::Vp8).unwrap().send(&packet, 0), Err(Error::TooLarge));
}
