//! Reading, decoding and writing picture files, within the memory the system has free.

use crate::picture_file::{budget, unzip};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use c3pixel::exif::Exif;
use c3pixel::file::{self, Format};
use c3pixel::gif;
use c3pixel::jpeg_dec::photo::Shrink;
use c3pixel::picture::{Error, Limits};
use c3pixel::Picture;
use photos_core::save;
use photos_core::view::View;
use thumbs::Details;
use meokit::{fs, sys};

/// Largest picture file that is read.
const FILE_MAX: usize = 64 << 20;
/// An edited picture is held about four times over at 4 bytes a pixel: as opened, as changed, and while
/// one of them is turned, replayed or saved.
const EDIT_BYTES_PER_PIXEL: usize = 16;

/// Most pixels a picture may have to be edited.
pub fn edit_pixels_max() -> usize {
    budget() / EDIT_BYTES_PER_PIXEL
}

/// A decoded file.
pub struct Loaded {
    /// The picture, or the frames of an animation with their times in hundredths of a second.
    pub frames: Vec<(Picture, u16)>,
    /// The upright size of the picture in the file. A JPEG may be decoded smaller than this.
    pub full: (usize, usize),
    pub exif: Exif,
    /// What the file says about itself, as text for the Info column.
    pub details: Details,
    /// When the file last changed, in seconds since 1970; None where the file system keeps no dates.
    pub modified: Option<u32>,
    pub file_bytes: usize,
    /// Milliseconds spent reading the file, and decoding it (turning it upright included).
    pub read_ms: u32,
    pub decode_ms: u32,
}

impl Loaded {
    pub fn picture(&self) -> &Picture {
        &self.frames[0].0
    }
    pub fn shrunk(&self) -> bool {
        self.picture().width() < self.full.0
    }
}

/// What the dialog says about a file that could not be shown.
pub fn message(e: Error) -> String {
    String::from(match e {
        Error::Invalid => "The file is damaged.",
        Error::Unsupported => "This kind of picture is not supported.",
        Error::TooLarge => "The picture is too large.",
    })
}

/// How large the decoded picture has to be.
#[derive(Clone, Copy)]
pub enum Need {
    /// Every pixel of the file.
    Full,
    /// Enough to show the whole picture in an area of this size.
    Fit((u32, u32)),
    /// At least this many pixels of the upright picture in each direction.
    AtLeast((usize, usize)),
}

impl Need {
    /// The least size of the decoded picture, for a file whose upright size is `full`.
    fn size(self, full: (usize, usize)) -> Option<(usize, usize)> {
        match self {
            Need::Full => None,
            Need::Fit(area) => {
                // The size the viewer will draw, which keeps the shape of the picture: a portrait photo in a
                // wide window needs far fewer pixels than the window is wide.
                let (w, h) = View::new((full.0 as u32, full.1 as u32), area).placement().scaled;
                Some((w as usize, h as usize))
            }
            Need::AtLeast(size) => Some(size),
        }
    }
}

/// Read and decode `path`. A JPEG may come out smaller than the file's picture, but not smaller than `need`.
/// The error is the line the dialog shows.
pub fn load(path: &str, need: Need) -> Result<Loaded, String> {
    let started = sys::now_ms();
    let budget = budget();
    let data = fs::read_limited(path, FILE_MAX.min(budget / 4)).map_err(|e| match e {
        fs::Error::TOO_BIG => message(Error::TooLarge),
        e => e.message(),
    })?;
    let read = sys::now_ms();
    let info = file::info(&data).map_err(message)?;
    let full = info.upright_size();
    let need = need.size(full);
    // A JPEG decoded small needs little memory for a large picture; the others are decoded whole.
    let small = info.format == Format::Jpeg && need.is_some_and(|n| Shrink::for_size(full, n) != Shrink::None);
    let limits = Limits { side: 16384, pixels: if small { Limits::default().pixels } else { budget / 12 } };
    let frames = if info.format == Format::Gif {
        animation(&data, &limits, budget / 4).map_err(message)?
    } else {
        Vec::from([(file::decode(&data, &limits, need, unzip).map_err(message)?, 0)])
    };
    let (read_ms, decode_ms) = (read.wrapping_sub(started), sys::now_ms().wrapping_sub(read));
    let details = thumbs::server::details(&data).unwrap_or_default();
    let modified = fs::followed_modified(path).ok().and_then(|(s, _)| u32::try_from(s).ok()).filter(|&s| s > 0);
    Ok(Loaded { frames, full, exif: info.exif, details, modified, file_bytes: data.len(), read_ms, decode_ms })
}

/// All frames of a GIF file while they fit into `room` bytes; else its first frame only.
fn animation(data: &[u8], limits: &Limits, room: usize) -> Result<Vec<(Picture, u16)>, Error> {
    let mut decoder = gif::Decoder::new(data, limits)?;
    let mut frames: Vec<(Picture, u16)> = Vec::new();
    let mut used = 0;
    loop {
        match decoder.next_frame() {
            Ok(Some(delay)) => {
                let picture = decoder.picture();
                used += picture.width() * picture.height() * 4;
                if used > room && !frames.is_empty() {
                    frames.truncate(1);
                    break;
                }
                frames.push((picture.clone(), delay));
            }
            Ok(None) => break,
            // a file that is cut off still shows what came before
            Err(_) if !frames.is_empty() => break,
            Err(e) => return Err(e),
        }
    }
    if frames.is_empty() {
        return Err(Error::Invalid);
    }
    Ok(frames)
}

/// The names of the files in `dir`.
pub fn names(dir: &str) -> Vec<String> {
    fs::read_dir(dir).unwrap_or_default().into_iter().filter(|e| !e.is_dir).map(|e| e.name).collect()
}

/// Write `picture` to `path` all at once (fs::save): a write that fails leaves the old file as it was, and
/// through a symbolic link the file it leads to is replaced.
pub fn save(path: &str, picture: &Picture, format: save::Format, quality: u8, exif: &Exif) -> Result<(), String> {
    let data = save::encode(picture, format, quality, exif).map_err(message)?;
    fs::save(path, &data).map_err(|e| format!("{}.", e.message()))
}
