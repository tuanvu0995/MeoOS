//! Host tool for measuring the encoder on real pictures: reads raw XRGB8888 pixels (little-endian `u32`,
//! `width * height` of them) and writes a PNG, printing the sizes and the time taken.
//!
//!     cargo run --release --example xrgb2png -- in.xrgb 1280 800 out.png

use c3pixel::{png, Frame};
use std::time::Instant;

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() != 5 {
        eprintln!("usage: xrgb2png IN.xrgb WIDTH HEIGHT OUT.png");
        std::process::exit(2);
    }
    let (w, h): (usize, usize) = (args[2].parse().expect("width"), args[3].parse().expect("height"));
    let raw = std::fs::read(&args[1]).expect("read input");
    let px: Vec<u32> = raw.as_chunks::<4>().0.iter().map(|c| u32::from_le_bytes(*c)).collect();
    let frame = Frame::new(&px, w, h, w).expect("the file is too short for that size");
    let start = Instant::now();
    let out = png::encode(&frame).expect("encode");
    let ms = start.elapsed().as_millis();
    std::fs::write(&args[4], &out).expect("write output");
    println!("{w} x {h}: {} bytes raw RGB, {} bytes PNG, {ms} ms", w * h * 3, out.len());
}
