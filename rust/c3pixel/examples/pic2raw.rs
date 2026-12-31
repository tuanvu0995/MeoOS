//! Decode picture files for tools/picture-test.py: `pic2raw SHRINK FILE...` writes FILE.raw beside each file:
//! width, height, 1 if transparent (32-bit little endian), then the pixels as 32-bit `0xAARRGGBB`. SHRINK is
//! 1 for the full size, or 2, 4, 8 to ask for that fraction. Prints one line per file: ok or the error.

#[path = "../tests/common/mod.rs"]
mod common;

use c3pixel::{file, picture::Limits};

fn main() {
    let mut args = std::env::args().skip(1);
    let shrink: usize = args.next().and_then(|a| a.parse().ok()).expect("usage: pic2raw SHRINK FILE...");
    for path in args {
        let data = std::fs::read(&path).expect("cannot read the file");
        let need = file::info(&data).ok().map(|i| i.upright_size()).map(|(w, h)| (w / shrink, h / shrink));
        match file::decode(&data, &Limits::default(), need, common::unzip) {
            Ok(p) => {
                let head = [p.width() as u32, p.height() as u32, u32::from(p.alpha)];
                let out: Vec<u8> = head.iter().chain(p.image.pixels()).flat_map(|v| v.to_le_bytes()).collect();
                std::fs::write(format!("{path}.raw"), out).expect("cannot write the result");
                println!("ok {path}");
            }
            Err(e) => println!("{e:?} {path}"),
        }
    }
}
