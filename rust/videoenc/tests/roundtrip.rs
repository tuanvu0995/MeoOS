//! What the encoder writes, the system's own decoder reads back as the same picture.
use c3video::Samples;
use videodec::{Codec, Decoder};
use videoenc::yuv::I420;
use videoenc::Encoder;

const W: usize = 161; // odd sides: the chroma planes round up
const H: usize = 99;

/// A grey gradient with a coloured block that moves with `n`.
fn picture(n: usize) -> Vec<u32> {
    let mut p: Vec<u32> = (0..W * H).map(|i| ((i % W) as u32) * 0x010101).collect();
    for y in 20..60 {
        for x in 10 + 5 * n..50 + 5 * n {
            p[y * W + x] = 0x00C0_3060;
        }
    }
    p
}

#[test]
fn packets_decode_to_the_pictures_given() {
    let mut encoder = Encoder::open(W, H, 2000).unwrap();
    let mut decoder = Decoder::open(Codec::Vp8).unwrap();
    for n in 0..8 {
        let pixels = picture(n);
        let packet = encoder.encode(&pixels, n as u64 * 40, 40, n == 5).unwrap().expect("a packet for every picture");
        assert_eq!(packet.key, n == 0 || n == 5);
        decoder.send(packet.data, n as i64).unwrap();
        let shown = decoder.next().unwrap().expect("a picture");
        assert_eq!((shown.picture.width, shown.picture.height), (W, H));
        let mut want = I420::new(W, H).unwrap();
        want.fill(&pixels);
        let Samples::Bits8(luma) = shown.picture.luma.samples else { panic!("8 bit") };
        let stride = shown.picture.luma.stride;
        let wrong: u64 = (0..H).flat_map(|y| (0..W).map(move |x| (x, y)))
            .map(|(x, y)| u64::from(luma[y * stride + x].abs_diff(want.y[y * W + x]))).sum();
        assert!(wrong / ((W * H) as u64) < 4, "picture {n}: mean difference {}", wrong / (W * H) as u64);
    }
}

#[test]
fn refuses_bad_sizes() {
    assert!(Encoder::open(0, 10, 500).is_err());
    assert!(Encoder::open(20_000, 10, 500).is_err());
    let mut e = Encoder::open(16, 16, 500).unwrap();
    assert!(e.encode(&[0; 4], 0, 40, false).is_err());
}
