//! Lists the tracks and packets of a media file, for `tools/container-test.py` and for looking into a file by
//! hand. Usage: packets FILE [SEEK_MICROSECONDS]

use c3container::{Error, Packet, Reader, Source};
use std::fs::File;
use std::os::unix::fs::FileExt;

struct Disk(File);

impl Source for Disk {
    fn len(&mut self) -> u64 {
        self.0.metadata().map_or(0, |m| m.len())
    }
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error> {
        self.0.read_at(buf, pos).map_err(|e| Error::Io(e.raw_os_error().unwrap_or(0)))
    }
}

/// CRC-32 as in zlib, to compare packet contents without printing them.
fn crc32(data: &[u8]) -> u32 {
    !data.iter().fold(!0u32, |crc, &b| {
        (0..8).fold(crc ^ u32::from(b), |c, _| if c & 1 != 0 { c >> 1 ^ 0xEDB8_8320 } else { c >> 1 })
    })
}

fn run(path: &str, seek: Option<i64>) -> Result<(), Error> {
    let file = File::open(path).map_err(|e| Error::Io(e.raw_os_error().unwrap_or(0)))?;
    let mut reader = Reader::open(Disk(file))?;
    println!("duration {:?}", reader.duration());
    println!("measured {}", reader.measure_duration()?);
    for (i, t) in reader.tracks().iter().enumerate() {
        println!("track {i} {:?}", t);
    }
    if let Some(time) = seek {
        println!("seek {}", reader.seek(time)?);
    }
    let mut p = Packet::default();
    while reader.read(&mut p)? {
        println!(
            "packet {} {} {} {} {} {:08x}",
            p.track, p.time, p.duration, u8::from(p.key), p.data.len(), crc32(&p.data)
        );
    }
    Ok(())
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let (path, seek) = match args.as_slice() {
        [path] => (path, None),
        [path, seek] => (path, seek.parse().ok()),
        _ => {
            eprintln!("usage: packets FILE [SEEK_MICROSECONDS]");
            std::process::exit(2);
        }
    };
    if let Err(e) = run(path, seek) {
        println!("error {e}");
        std::process::exit(1);
    }
}
