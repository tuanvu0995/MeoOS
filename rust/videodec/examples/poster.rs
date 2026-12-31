//! Write the poster of a video to a file (PPM, or the cover as it is) and print what was found.
//!
//!     poster VIDEO OUT [MAX_WIDTH MAX_HEIGHT]
use std::fs::File;
use std::io::{Read, Seek, SeekFrom};
use std::time::Instant;
use videodec::poster::{poster, Image};

/// Counts what is read.
struct Counted<'a>(File, &'a mut u64);

impl c3container::Source for Counted<'_> {
    fn len(&mut self) -> u64 {
        self.0.metadata().map_or(0, |m| m.len())
    }

    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, c3container::Error> {
        let n = self.0.seek(SeekFrom::Start(pos)).and_then(|_| self.0.read(buf));
        let n = n.map_err(|e| c3container::Error::Io(-e.raw_os_error().unwrap_or(5)))?;
        *self.1 += n as u64;
        Ok(n)
    }
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let [video, out, size @ ..] = &args[..] else { return Err("usage: poster VIDEO OUT [WIDTH HEIGHT]".into()) };
    let size: Vec<usize> = size.iter().map(|s| s.parse()).collect::<Result<_, _>>()?;
    let (width, height) = if let [w, h] = size[..] { (w, h) } else { (256, 256) };
    let (mut read, start) = (0, Instant::now());
    let found = poster(Counted(File::open(video)?, &mut read), width, height);
    let time = start.elapsed().as_secs_f64() * 1000.0;
    match found {
        Err(e) => println!("{e:?}"),
        Ok(p) => {
            print!("{}x{} {:?} ", p.width, p.height, p.duration);
            match p.image {
                Err(e) => print!("{e:?}"),
                Ok(Image::Cover(bytes)) => {
                    print!("cover of {} bytes", bytes.len());
                    std::fs::write(out, bytes)?;
                }
                Ok(Image::Pixels { width, height, pixels }) => {
                    print!("frame {width}x{height}");
                    let mut ppm = format!("P6 {width} {height} 255\n").into_bytes();
                    ppm.extend(pixels.iter().flat_map(|p| [(p >> 16) as u8, (p >> 8) as u8, *p as u8]));
                    std::fs::write(out, ppm)?;
                }
            }
            println!(", {time:.0} ms, {} KB read", read / 1024);
        }
    }
    Ok(())
}
