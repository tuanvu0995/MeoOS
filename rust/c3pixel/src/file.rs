//! One way in for every picture file: recognise the format by its first bytes and decode it.

use crate::exif::Exif;
use crate::jpeg_dec::photo::{self, Shrink};
use crate::orient::Orientation;
use crate::picture::{Error, Limits, Picture};
use crate::png_dec::{Packed, Unzip};
use crate::{bmp, gif, png_dec};
use alloc::boxed::Box;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Format {
    Jpeg,
    Png,
    Gif,
    Bmp,
}

impl Format {
    /// From the first bytes of a file; 8 are enough. The name of the file plays no part.
    pub fn detect(data: &[u8]) -> Option<Format> {
        match data {
            [0xFF, 0xD8, 0xFF, ..] => Some(Format::Jpeg),
            [0x89, b'P', b'N', b'G', ..] => Some(Format::Png),
            [b'G', b'I', b'F', b'8', ..] => Some(Format::Gif),
            [b'B', b'M', ..] => Some(Format::Bmp),
            _ => None,
        }
    }
}

/// What the headers say about a file.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Info {
    pub format: Format,
    /// The size as stored, before `exif.orientation` is applied.
    pub width: usize,
    pub height: usize,
    pub exif: Exif,
}

impl Info {
    /// The size of the upright picture.
    pub fn upright_size(&self) -> (usize, usize) {
        self.exif.orientation.size(self.width, self.height)
    }
}

pub fn info(data: &[u8]) -> Result<Info, Error> {
    let format = Format::detect(data).ok_or(Error::Unsupported)?;
    let (width, height) = match format {
        Format::Jpeg => photo::dimensions(data)?,
        Format::Png => png_dec::dimensions(data)?,
        Format::Gif => gif::dimensions(data)?,
        Format::Bmp => bmp::dimensions(data)?,
    };
    let exif = if format == Format::Jpeg { Exif::of_jpeg(data) } else { Exif::default() };
    Ok(Info { format, width, height, exif })
}

/// The camera's own small copy of a JPEG photo, upright, when it is at least `need` in both directions and has
/// the shape of the photo (some cameras add black bars, and some editors leave an old copy behind; a copy of
/// another shape is certainly one of these).
pub fn thumbnail(data: &[u8], info: &Info, need: (usize, usize)) -> Option<Picture> {
    let small = crate::exif::thumbnail(data)?;
    let (w, h) = photo::dimensions(small).ok()?;
    let turned = info.exif.orientation.size(w, h);
    // Within 2% of the photo's width to height.
    let (a, b) = (w as u64 * info.height as u64, h as u64 * info.width as u64);
    if turned.0 < need.0 || turned.1 < need.1 || a.abs_diff(b) * 50 > a.max(b) {
        return None;
    }
    // A thumbnail is tiny; anything larger is not one.
    let limits = Limits { side: 1024, pixels: 1 << 19 };
    let image = photo::decode(small, &limits, Shrink::None).ok()?;
    let image = crate::orient::apply(&image, info.exif.orientation).ok()?;
    Some(Picture::opaque(image))
}

/// Decode a file and lay it upright. An animation gives its first frame (use `gif` for the others).
///
/// With `need`, the caller wants to show the upright picture at that size at most: a JPEG file is then
/// decoded at a fraction of its size where that is enough, which saves most of the time and memory. The
/// result is at least as large as `need`, unless the file itself is smaller.
pub fn decode<'a>(
    data: &'a [u8],
    limits: &Limits,
    need: Option<(usize, usize)>,
    unzip: impl FnOnce(Packed<'a>) -> Box<dyn Unzip + 'a>,
) -> Result<Picture, Error> {
    let i = info(data)?;
    let mut p = match i.format {
        Format::Jpeg => {
            let shrink = need.map_or(Shrink::None, |n| Shrink::for_size(i.upright_size(), n));
            Picture::opaque(photo::decode(data, limits, shrink)?)
        }
        Format::Png => png_dec::decode(data, limits, unzip)?,
        Format::Bmp => bmp::decode(data, limits)?,
        Format::Gif => {
            let mut d = gif::Decoder::new(data, limits)?;
            d.next_frame()?.ok_or(Error::Invalid)?;
            d.into_picture()
        }
    };
    if i.exif.orientation != Orientation::Upright {
        p.image = crate::orient::apply(&p.image, i.exif.orientation)?;
    }
    Ok(p)
}
