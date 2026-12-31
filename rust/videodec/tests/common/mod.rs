//! The test clips: 12 pictures each, a key frame every 6 (FFmpeg's testsrc2, 96x64).
#![allow(dead_code)] // each test program uses a part

use c3container::{Packet, Reader};
use videodec::Codec;

pub const CLIPS: [(Codec, &[u8]); 5] = [
    (Codec::Av1, include_bytes!("../data/av1.webm")),
    (Codec::Av1, include_bytes!("../data/av1_444_10bit.webm")),
    (Codec::Vp8, include_bytes!("../data/vp8.webm")),
    (Codec::Vp9, include_bytes!("../data/vp9.webm")),
    (Codec::Vp9, include_bytes!("../data/vp9_10bit.webm")),
];

pub fn packets(file: &[u8]) -> Vec<Packet> {
    let mut reader = Reader::open(file).unwrap();
    let mut all = Vec::new();
    let mut packet = Packet::default();
    while reader.read(&mut packet).unwrap() {
        all.push(std::mem::take(&mut packet));
    }
    all
}
