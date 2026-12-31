//! Shared by the tests: files in memory and the sound that tests/fixtures/make.py encoded.
#![allow(dead_code)]
use audiodec::{AudioFile, Error, Source};

pub struct Memory {
    pub data: Vec<u8>,
    pub pos: usize,
}

impl Memory {
    pub fn new(data: Vec<u8>) -> Memory {
        Memory { data, pos: 0 }
    }
}

impl Source for Memory {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, Error> {
        let rest = &self.data[self.pos.min(self.data.len())..];
        let n = rest.len().min(buf.len());
        buf[..n].copy_from_slice(&rest[..n]);
        self.pos += n;
        Ok(n)
    }
    fn seek(&mut self, pos: u64) -> Result<(), Error> {
        self.pos = pos as usize;
        Ok(())
    }
    fn len(&self) -> u64 {
        self.data.len() as u64
    }
}

pub fn fixture(name: &str) -> Vec<u8> {
    std::fs::read(format!("{}/tests/fixtures/{name}", env!("CARGO_MANIFEST_DIR"))).unwrap()
}

pub fn open(name: &str) -> AudioFile {
    AudioFile::open(Memory::new(fixture(name))).unwrap()
}

/// All samples of a file. Checks that the chunks follow each other.
pub fn decode_all(file: &mut AudioFile) -> Vec<i16> {
    let mut all = Vec::new();
    while let Some(chunk) = file.next_chunk().unwrap() {
        assert_eq!(chunk.start as usize * 2, all.len());
        all.extend_from_slice(chunk.samples);
    }
    all
}

/// The sound of make.py at any sample rate, as interleaved stereo.
pub fn original(rate: u32, frames: usize) -> Vec<f64> {
    use std::f64::consts::TAU;
    let sample = |frame: usize, a: f64, b: f64| {
        let t = frame as f64 / f64::from(rate);
        let level = 0.3 + 0.2 * (TAU * 1.7 * t).sin();
        32767.0 * level * ((TAU * a * t).sin() + 0.5 * (TAU * b * t).sin())
    };
    (0..frames)
        .flat_map(|i| [sample(i, 440.0, 1310.0), sample(i, 523.25, 1870.0)])
        .collect()
}

/// Signal to noise ratio in dB of `decoded` against `original`.
pub fn snr(original: &[f64], decoded: &[i16]) -> f64 {
    let signal: f64 = original.iter().map(|x| x * x).sum();
    let noise: f64 = original
        .iter()
        .zip(decoded)
        .map(|(x, &y)| (x - f64::from(y)).powi(2))
        .sum();
    10.0 * (signal / noise.max(1e-9)).log10()
}
