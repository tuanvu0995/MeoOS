//! Decode a file's video track: time and memory, or with `--raw` the planes on standard output, for comparison with
//! FFmpeg (tools/video-test.py).
//!
//!     decode [--threads N] [--raw | --show WIDTH HEIGHT] FILE
use c3container::{Kind, Packet, Reader};
use c3video::{Converter, Picture, Plane, Samples};
use std::error::Error;
use std::io::Write;
use std::time::{Duration, Instant};
use videodec::{Codec, Decoder};

fn write_plane(out: &mut impl Write, plane: &Plane, width: usize, height: usize) -> std::io::Result<()> {
    for y in 0..height {
        let row = y * plane.stride..y * plane.stride + width;
        match plane.samples {
            Samples::Bits8(s) => out.write_all(&s[row])?,
            Samples::Wide(s, _) => {
                let bytes: Vec<u8> = s[row].iter().flat_map(|v| v.to_le_bytes()).collect();
                out.write_all(&bytes)?;
            }
        }
    }
    Ok(())
}

fn write(out: &mut impl Write, p: &Picture) -> std::io::Result<()> {
    write_plane(out, &p.luma, p.width, p.height)?;
    let (w, h) = p.chroma_size();
    p.chroma.iter().flatten().try_for_each(|c| write_plane(out, c, w, h))
}

fn main() -> Result<(), Box<dyn Error>> {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    let mut threads = 1;
    if args[0] == "--threads" {
        threads = args[1].parse()?;
        args.drain(..2);
    }
    let raw = args[0] == "--raw";
    let size = if args[0] == "--show" { Some((args[1].parse::<usize>()?, args[2].parse::<usize>()?)) } else { None };
    let file = std::fs::read(args.last().unwrap())?;
    let mut reader = Reader::open(&file[..])?;
    let track = reader.tracks().iter().position(|t| matches!(t.kind, Kind::Video(_))).ok_or("no video")?;
    let codec = match reader.tracks()[track].codec {
        c3container::Codec::Av1 => Codec::Av1,
        c3container::Codec::Vp8 => Codec::Vp8,
        c3container::Codec::Vp9 => Codec::Vp9,
        _ => return Err("not a codec of this crate".into()),
    };
    for i in 0..reader.tracks().len() {
        reader.enable(i, i == track);
    }
    let mut decoder = Decoder::open_threaded(codec, threads)?;
    let mut converter = Converter::new();
    let mut screen = size.map(|(w, h)| vec![0u32; w * h]);
    let mut out = std::io::BufWriter::new(std::io::stdout().lock());
    let mut packet = Packet::default();
    let (mut pictures, mut errors) = (0u32, 0u32);
    let (mut decoding, mut showing, mut longest) = (Duration::ZERO, Duration::ZERO, Duration::ZERO);
    while reader.read(&mut packet)? {
        let start = Instant::now();
        let mut elsewhere = Duration::ZERO;
        if decoder.send(&packet.data, packet.time).is_err() {
            errors += 1;
            continue;
        }
        loop {
            match decoder.next() {
                Ok(Some(shown)) => {
                    let start = Instant::now();
                    pictures += 1;
                    if raw {
                        write(&mut out, &shown.picture)?;
                    }
                    if let (Some(pixels), Some((w, h))) = (&mut screen, size) {
                        converter.draw(&shown.picture, 0, pixels, w, w, h);
                    }
                    elsewhere += start.elapsed();
                }
                Ok(None) => break,
                Err(_) => errors += 1,
            }
        }
        let time = start.elapsed() - elsewhere;
        decoding += time;
        showing += elsewhere;
        longest = longest.max(time);
    }
    let each = |d: Duration| d.as_secs_f64() * 1000.0 / f64::from(pictures.max(1));
    eprintln!(
        "{pictures} pictures, {errors} errors, decode {:.2} ms (longest {:.2}), show {:.2} ms",
        each(decoding),
        longest.as_secs_f64() * 1000.0,
        each(showing)
    );
    Ok(())
}
