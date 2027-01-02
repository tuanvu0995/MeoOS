//! The user's own picture as wallpaper: the copy kept in the home folder, taken by `set_wallpaper` and decoded
//! to the pixels that show (docs/ui/desktop.md).

use super::wallpaper::{place, Position};
use crate::picture_file;
use alloc::vec::Vec;
use c3pixel::file::{self, Format};
use c3pixel::frame::Rect;
use c3pixel::picture::Limits;
use c3pixel::{resample, Image};
use meokit::{fs, sandbox};

/// Where the copy is kept, under the home folder.
const FILE: &str = ".wallpaper";
/// Exists while the copy is being decoded: found at the start of a decoding, the last one ended the program.
const GUARD: &str = ".wallpaper.decoding";
/// Largest picture file that is taken, in bytes.
const FILE_MAX: usize = 32 << 20;

#[derive(Debug)]
pub enum Error {
    /// Not a picture of a kind that can be decoded (PNG, JPEG, GIF, BMP), or a damaged one.
    NotAPicture,
    /// The file, or the picture for the memory that is free.
    TooLarge,
    Files(fs::Error),
    /// The setting could not be saved.
    Settings,
}

impl Error {
    /// The words that end "Cannot use <file>: ...".
    pub fn reason(&self) -> alloc::string::String {
        match self {
            Error::NotAPicture => "it is not a picture that can be shown".into(),
            Error::TooLarge => "it is too large".into(),
            Error::Files(e) => e.message(),
            Error::Settings => "the setting could not be saved".into(),
        }
    }
}

fn in_home(name: &str) -> alloc::string::String {
    fs::join(&sandbox::home_dir(), name)
}

/// The file's bytes, when it is a picture that can be decoded now.
fn read(path: &str) -> Result<Vec<u8>, Error> {
    let budget = picture_file::budget();
    let data = fs::read_limited(path, FILE_MAX.min(budget / 4)).map_err(|e| match e {
        fs::Error::TOO_BIG => Error::TooLarge,
        e => Error::Files(e),
    })?;
    let info = file::info(&data).map_err(|_| Error::NotAPicture)?;
    // a JPEG can be decoded at a fraction of its size; the others are decoded whole
    let pixels = if info.format == Format::Jpeg { Limits::default().pixels } else { budget / 12 };
    limits(pixels).check(info.width, info.height).map_err(|_| Error::TooLarge)?;
    Ok(data)
}

fn limits(pixels: usize) -> Limits {
    Limits { side: Limits::default().side, pixels }
}

/// Keep a copy of the picture at `path`.
pub fn keep(path: &str) -> Result<(), Error> {
    let data = read(path)?;
    // the copy is a new file of its own: nothing left at the name, a link neither, is written through
    let part = in_home(".wallpaper.part");
    let _ = fs::remove(&part);
    let written = fs::File::create_new(&part).and_then(|mut f| f.write_all(&data));
    if let Err(e) = written.and_then(|()| fs::rename(&part, &in_home(FILE))) {
        let _ = fs::remove(&part);
        return Err(Error::Files(e));
    }
    let _ = fs::remove(&in_home(GUARD));
    Ok(())
}

/// The shown part of the picture and where it stands on the screen.
pub struct Own {
    image: Image,
    at: (i32, i32),
}

impl Own {
    /// Decode the kept copy for a screen of this size; what is transparent shows `background` (0x00RRGGBB).
    /// `None` when there is no copy, it cannot be decoded, or decoding it ended the program before. Everything
    /// that reads the picture's bytes runs under the guard file, the headers too.
    pub fn load(screen: (i32, i32), position: Position, background: u32) -> Option<Own> {
        let guard = in_home(GUARD);
        if fs::exists(&guard) {
            return None;
        }
        let copy = in_home(FILE);
        if !fs::exists(&copy) {
            return None;
        }
        fs::File::create_new(&guard).ok()?;
        let screen = (screen.0.max(0) as u32, screen.1.max(0) as u32);
        let own = read(&copy).ok().and_then(|data| Self::decode(&data, screen, position, background));
        let _ = fs::remove(&guard);
        own
    }

    fn decode(data: &[u8], screen: (u32, u32), position: Position, background: u32) -> Option<Own> {
        let size = |(w, h): (usize, usize)| (u32::try_from(w).unwrap_or(0), u32::try_from(h).unwrap_or(0));
        let info = file::info(data).ok()?;
        let full = size(info.upright_size());
        // a smaller decoding will do when the picture is shown smaller
        let need = match position {
            Position::Centre => None,
            _ => place(full, screen, position).map(|p| (p.scaled.0 as usize, p.scaled.1 as usize)),
        };
        // `read` has checked the size; a JPEG's full size is within the default
        let picture = file::decode(data, &Limits::default(), need, picture_file::unzip).ok()?;
        let decoded = size((picture.width(), picture.height()));
        // the size on the screen follows from the file, not from what was decoded of it
        let p = place(full, screen, position)?;
        let image = picture.flatten(background);
        let window = Rect::new(p.from.0 as i32, p.from.1 as i32, p.size.0 as i32, p.size.1 as i32);
        let image = if decoded == p.scaled && p.from == (0, 0) && p.size == p.scaled {
            image
        } else {
            resample::window(&image.frame(), false, p.scaled, window).ok()?
        };
        Some(Own { image, at: (p.at.0 as i32, p.at.1 as i32) })
    }

    /// Put the picture's part of screen row `y` into `out`, which starts at column `x0`.
    pub fn row(&self, y: i32, x0: i32, out: &mut [u32]) {
        let (w, h) = (self.image.width() as i32, self.image.height() as i32);
        let y = y - self.at.1;
        if y < 0 || y >= h {
            return;
        }
        let from = (self.at.0 - x0).max(0);
        let to = (self.at.0 + w - x0).min(out.len() as i32);
        if from < to {
            let line = self.image.frame().row(y as usize);
            out[from as usize..to as usize].copy_from_slice(&line[(from + x0 - self.at.0) as usize..(to + x0 - self.at.0) as usize]);
        }
    }
}
