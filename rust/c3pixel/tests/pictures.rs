//! Whole files through `file::decode`: exact results, limits, and damage of every kind.
//!
//! `C3PIXEL_ROUNDS=1000000 cargo test --release --test pictures` runs the random part for longer.

mod common;

use c3pixel::file::{decode, info, Format};
use c3pixel::jpeg_dec::photo::{self, Shrink};
use c3pixel::picture::{Error, Limits, Picture};
use c3pixel::{gif, orient::Orientation};
use common::unzip;
use std::path::PathBuf;

/// Small, so that a damaged size costs no time.
const LIMITS: Limits = Limits { side: 4096, pixels: 1 << 16 };

fn folder() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("tests/fixtures/pictures")
}

fn load(name: &str) -> Vec<u8> {
    std::fs::read(folder().join(name)).unwrap()
}

fn all() -> Vec<(String, Vec<u8>)> {
    let mut names: Vec<String> =
        std::fs::read_dir(folder()).unwrap().map(|e| e.unwrap().file_name().into_string().unwrap()).collect();
    names.retain(|n| !n.ends_with(".txt"));
    names.sort();
    names.into_iter().map(|n| (n.clone(), load(&n))).collect()
}

fn crc32(data: impl Iterator<Item = u8>) -> u32 {
    !data.fold(!0u32, |c, b| {
        (0..8).fold(c ^ u32::from(b), |c, _| if c & 1 != 0 { c >> 1 ^ 0xEDB8_8320 } else { c >> 1 })
    })
}

fn rgba(p: &Picture) -> impl Iterator<Item = u8> + '_ {
    p.image.pixels().iter().flat_map(|v| {
        let v = if p.alpha { *v } else { *v | 0xFF00_0000 };
        if v >> 24 == 0 {
            [0; 4]
        } else {
            v.rotate_left(8).to_be_bytes()
        }
    })
}

#[test]
fn exact_files_match_the_reference() {
    let list = String::from_utf8(load("expected.txt")).unwrap();
    for line in list.lines() {
        let f: Vec<&str> = line.split(' ').collect();
        let p = decode(&load(f[0]), &LIMITS, None, unzip).unwrap();
        assert_eq!((p.width().to_string(), p.height().to_string()), (f[1].into(), f[2].into()), "{line}");
        assert_eq!(format!("{:08x}", crc32(rgba(&p))), f[3], "{line}");
    }
    assert!(list.lines().count() >= 10);
}

#[test]
fn a_progressive_file_gives_what_the_baseline_file_gives() {
    for kind in ["444", "420"] {
        for shrink in [Shrink::None, Shrink::Half, Shrink::Quarter, Shrink::Eighth] {
            let a = photo::decode(&load(&format!("baseline-{kind}.jpg")), &LIMITS, shrink).unwrap();
            let b = photo::decode(&load(&format!("progressive-{kind}.jpg")), &LIMITS, shrink).unwrap();
            assert_eq!((a.width(), a.height()), (19usize.div_ceil(shrink as usize), 13usize.div_ceil(shrink as usize)));
            assert!(a.pixels() == b.pixels(), "{kind} {shrink:?}");
        }
    }
}

#[test]
fn a_turned_photo_comes_out_upright() {
    let data = load("turned.jpg");
    let i = info(&data).unwrap();
    assert_eq!((i.format, i.width, i.height), (Format::Jpeg, 19, 13));
    assert_ne!(i.exif.orientation, Orientation::Upright);
    let p = decode(&data, &LIMITS, None, unzip).unwrap();
    assert_eq!((p.width(), p.height()), (13, 19));
    assert_eq!(i.upright_size(), (13, 19));
}

#[test]
fn an_animation_has_all_its_frames() {
    let data = load("two-frames.gif");
    let mut d = gif::Decoder::new(&data, &LIMITS).unwrap();
    d.next_frame().unwrap().unwrap();
    let first = d.picture().image.pixels().to_vec();
    d.next_frame().unwrap().unwrap();
    assert!(first != d.picture().image.pixels());
    assert_eq!(d.next_frame().unwrap(), None);
}

#[test]
fn limits_hold_for_every_format() {
    for (name, data) in all() {
        for limits in [Limits { side: 12, pixels: 1 << 20 }, Limits { side: 100, pixels: 200 }] {
            assert_eq!(decode(&data, &limits, None, unzip).err(), Some(Error::TooLarge), "{name}");
        }
    }
}

/// Everything a program does with a file. Only a panic or an endless loop is a failure.
fn poke(data: &[u8]) {
    let _ = info(data);
    if let Ok(p) = decode(data, &LIMITS, None, unzip) {
        assert_eq!(p.image.pixels().len(), p.width() * p.height());
    }
    let _ = decode(data, &LIMITS, Some((4, 4)), unzip);
    if let Ok(mut d) = gif::Decoder::new(data, &LIMITS) {
        for _ in 0..20 {
            if !matches!(d.next_frame(), Ok(Some(_))) {
                break;
            }
        }
    }
}

#[test]
fn files_cut_anywhere() {
    for (_, data) in all() {
        (0..data.len()).for_each(|n| poke(&data[..n]));
    }
}

struct Rng(u64);

impl Rng {
    fn next(&mut self, below: usize) -> usize {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 16) as usize % below
    }
}

#[test]
fn random_damage() {
    let rounds = std::env::var("C3PIXEL_ROUNDS").ok().and_then(|v| v.parse().ok()).unwrap_or(20_000);
    let files = all();
    let mut rng = Rng(std::env::var("C3PIXEL_SEED").ok().and_then(|v| v.parse().ok()).unwrap_or(0x5EED));
    for _ in 0..rounds {
        let mut data = files[rng.next(files.len())].1.clone();
        match rng.next(4) {
            0 => {
                let (at, len) = (rng.next(data.len()), rng.next(40));
                let end = (at + len).min(data.len());
                data.drain(at..end);
            }
            1 => {
                let (at, from) = (rng.next(data.len()), rng.next(data.len()));
                let piece = data[from..(from + rng.next(60)).min(data.len())].to_vec();
                data.splice(at..at, piece);
            }
            _ => {}
        }
        for _ in 0..=rng.next(6) {
            let at = rng.next(data.len());
            data[at] = match rng.next(4) {
                0 => 0xFF,
                1 => 0,
                2 => data[at] ^ 1 << rng.next(8),
                _ => rng.next(256) as u8,
            };
        }
        fix_png(&mut data);
        poke(&data);
    }
}

/// Give the chunks of a damaged PNG file right checksums, or the decoder would refuse it at once.
fn fix_png(data: &mut [u8]) {
    if !data.starts_with(b"\x89PNG") {
        return;
    }
    let mut at = 8;
    while let Some(len) = data.get(at..at + 4).map(|b| u32::from_be_bytes(b.try_into().unwrap()) as usize) {
        let end = at + 8 + len;
        let Some(body) = data.get(at + 4..end) else { break };
        let crc = crc32(body.iter().copied()).to_be_bytes();
        if let Some(c) = data.get_mut(end..end + 4) {
            c.copy_from_slice(&crc);
        }
        at = end + 4;
    }
}

/// A JPEG file with `small` as the thumbnail of its EXIF block.
fn with_thumbnail(photo: &[u8], small: &[u8]) -> Vec<u8> {
    let mut tiff = b"MM\0\x2A\0\0\0\x08\0\0\0\0\0\x0E".to_vec();
    tiff.extend_from_slice(&2u16.to_be_bytes());
    for (tag, value) in [(0x0201u16, 44u32), (0x0202, small.len() as u32)] {
        tiff.extend_from_slice(&tag.to_be_bytes());
        tiff.extend_from_slice(&4u16.to_be_bytes());
        tiff.extend_from_slice(&1u32.to_be_bytes());
        tiff.extend_from_slice(&value.to_be_bytes());
    }
    tiff.extend_from_slice(&[0; 4]);
    assert_eq!(tiff.len(), 44);
    tiff.extend_from_slice(small);
    let mut out = photo[..2].to_vec();
    out.extend_from_slice(&[0xFF, 0xE1]);
    out.extend_from_slice(&(tiff.len() as u16 + 8).to_be_bytes());
    out.extend_from_slice(b"Exif\0\0");
    out.extend_from_slice(&tiff);
    out.extend_from_slice(&photo[2..]);
    out
}

#[test]
fn a_photo_has_its_thumbnail() {
    let (photo, small) = (load("baseline-444.jpg"), load("progressive-420.jpg"));
    let data = with_thumbnail(&photo, &small);
    let i = info(&data).unwrap();
    assert_eq!(c3pixel::exif::thumbnail(&data), Some(&small[..]));
    assert_eq!(c3pixel::file::thumbnail(&data, &i, (19, 13)).map(|p| p.width()), Some(19));
    assert!(c3pixel::file::thumbnail(&data, &i, (20, 13)).is_none(), "too small for the need");
    // Another shape: not this picture.
    let odd = info(&data).map(|i| c3pixel::file::Info { height: 19, ..i }).unwrap();
    assert!(c3pixel::file::thumbnail(&data, &odd, (8, 8)).is_none());
    assert!(c3pixel::file::thumbnail(&photo, &info(&photo).unwrap(), (1, 1)).is_none());
    (0..data.len()).for_each(|n| {
        let _ = c3pixel::exif::thumbnail(&data[..n]);
    });
    for at in 0..60 {
        for v in [0, 1, 0x7F, 0xFF] {
            let mut d = data.clone();
            d[at] = v;
            let _ = c3pixel::exif::thumbnail(&d);
            poke(&d);
        }
    }
}
