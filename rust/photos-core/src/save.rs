//! The file written for an edited picture, and its name. Only JPEG and PNG are written.
//!
//! The app saves the bytes with meokit's `fs::save`: a hidden file beside the target (`.name.part`, which `folder`
//! does not list) then takes its place, so that a full disk or a power cut never leaves half a picture in place of
//! a good one.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use c3pixel::exif::Exif;
use c3pixel::jpeg_enc::{self, Source, Subsampling};
use c3pixel::picture::Error;
use c3pixel::{png, Picture};

/// The "Quality" slider's value when the dialog opens.
pub const QUALITY: u8 = 85;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Format {
    Jpeg,
    Png,
}

impl Format {
    /// The format a file of this name is saved in, or None for a name whose format cannot be written (the
    /// app then offers "Save as").
    pub fn of_name(name: &str) -> Option<Format> {
        let ending = name.rsplit_once('.')?.1;
        if ending.eq_ignore_ascii_case("jpg") || ending.eq_ignore_ascii_case("jpeg") {
            Some(Format::Jpeg)
        } else if ending.eq_ignore_ascii_case("png") {
            Some(Format::Png)
        } else {
            None
        }
    }

    pub const fn ending(self) -> &'static str {
        match self {
            Format::Jpeg => "jpg",
            Format::Png => "png",
        }
    }
}

/// The complete file. JPEG has no transparency, so a transparent picture is laid on white. `exif` is the
/// opened photo's; only camera and date are kept (see `c3pixel::exif`).
pub fn encode(picture: &Picture, format: Format, quality: u8, exif: &Exif) -> Result<Vec<u8>, Error> {
    match format {
        Format::Png => {
            let frame = picture.image.frame();
            let data = if picture.alpha { png::encode_alpha(&frame) } else { png::encode(&frame) };
            data.map_err(|_| Error::TooLarge)
        }
        Format::Jpeg => {
            let flat = picture.alpha.then(|| picture.clone().flatten(0x00FF_FFFF));
            let frame = flat.as_ref().unwrap_or(&picture.image).frame();
            let mut data =
                jpeg_enc::encode(&Source::Xrgb(frame), quality, Subsampling::S420).map_err(|_| Error::TooLarge)?;
            exif.add_to_jpeg(&mut data);
            Ok(data)
        }
    }
}

/// The name "Save as" proposes: "lake.jpg" gives "lake-2.jpg", and the next free number after that.
/// `taken` says whether a name is in use in the folder.
pub fn copy_name(name: &str, format: Format, taken: impl Fn(&str) -> bool) -> String {
    let stem = name.rsplit_once('.').map_or(name, |(s, _)| s);
    // "lake-2" goes on to "lake-3"; a long number, such as a date, is part of the name.
    let (base, from) = match stem.rsplit_once('-') {
        Some((base, n)) if !base.is_empty() && (1..=3).contains(&n.len()) => match n.parse::<u32>() {
            Ok(n) => (base, n + 1),
            Err(_) => (stem, 2),
        },
        _ => (stem, 2),
    };
    let named = |n: u32| format!("{base}-{n}.{}", format.ending());
    (from..from + 10_000).map(named).find(|n| !taken(n)).unwrap_or_else(|| named(from))
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;
    use c3pixel::jpeg_dec::photo::{self, Shrink};
    use c3pixel::picture::Limits;
    use c3pixel::Image;

    #[test]
    fn formats_by_name() {
        assert_eq!(Format::of_name("a.JPeg"), Some(Format::Jpeg));
        assert_eq!(Format::of_name("a.png"), Some(Format::Png));
        assert_eq!(Format::of_name("a.gif"), None);
        assert_eq!(Format::of_name("png"), None);
    }

    #[test]
    fn names() {
        let free = |_: &str| false;
        assert_eq!(copy_name("lake.jpg", Format::Jpeg, free), "lake-2.jpg");
        assert_eq!(copy_name("lake-2.jpg", Format::Png, free), "lake-3.png");
        assert_eq!(copy_name("trip-2026.gif", Format::Png, free), "trip-2026-2.png");
        assert_eq!(copy_name("lake.jpg", Format::Jpeg, |n| n == "lake-2.jpg" || n == "lake-3.jpg"), "lake-4.jpg");
        assert_eq!(copy_name("noending", Format::Png, free), "noending-2.png");
        assert!(!crate::folder::is_picture(".lake.jpg.part"));
    }

    #[test]
    fn transparent_picture_in_both_formats() {
        let p = Picture { image: Image::from_vec(vec![0x0012_3456; 64], 8, 8).unwrap(), alpha: true };
        let exif = Exif { model: b"Test".to_vec(), ..Exif::default() };
        let jpeg = encode(&p, Format::Jpeg, 90, &exif).unwrap();
        let back = photo::decode(&jpeg, &Limits::default(), Shrink::None).unwrap();
        assert_eq!(back.pixels()[0], 0x00FF_FFFF, "invisible pixels become white");
        assert_eq!(Exif::of_jpeg(&jpeg).model, b"Test");
        let png = encode(&p, Format::Png, 0, &exif).unwrap();
        assert_eq!(png[25], 6, "RGBA");
    }
}
