//! The photo files: `<home>/Pictures/Camera/IMG_YYYYMMDD_HHMMSS.jpg` in local time, and the thumbnail of
//! the last one.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

use c3apps::{realpx, zonepick};
use c3pixel::{jpeg_dec, scale, Image};
use capture_core::name::{self, DateTime, Files};
use meokit::tz::Table;
use meokit::{fs, sandbox, settings};

/// The folder as the status bar names it.
pub const FOLDER: &str = "Pictures/Camera";

struct Disk;

impl Files for Disk {
    fn exists(&self, path: &str) -> bool {
        fs::exists(path)
    }
    fn create_dir(&mut self, path: &str) -> bool {
        fs::create_dir(path).is_ok()
    }
}

/// The time the user sees; `None` while the clock is not set.
fn local_time() -> Option<DateTime> {
    let utc = settings::now_utc();
    if utc == 0 {
        return None;
    }
    let zone = settings::get_string("time.zone").unwrap_or_default();
    let table = settings::time_zone_table().unwrap_or_default();
    let offset = zonepick::utc_offset(Table::new(&table).as_ref(), &zone, utc);
    Some(DateTime::from_unix(i64::from(utc), offset))
}

/// Write a photo. The path, or why not, as the status bar shows it.
pub fn save(jpeg: &[u8]) -> Result<String, String> {
    let home = sandbox::home_dir();
    if !home.starts_with('/') {
        return Err(String::from("No home folder"));
    }
    let path = name::prepare_photo(&mut Disk, &home, local_time().as_ref()).map_err(|e| {
        String::from(match e {
            name::Error::NoFolder => "Cannot create the folder",
            name::Error::NoFreeName => "No free file name",
        })
    })?;
    fs::save(&path, jpeg).map_err(|e| format!("Not saved: {}", e.message()))?;
    Ok(path)
}

/// The newest photo of the folder, by name.
pub fn last() -> Option<String> {
    let folder = format!("{}/{}", sandbox::home_dir().trim_end_matches('/'), FOLDER);
    let newest = fs::read_dir(&folder)
        .ok()?
        .into_iter()
        .filter(|e| !e.is_dir && e.name.starts_with("IMG_") && e.name.ends_with(".jpg"))
        .map(|e| e.name)
        .max()?;
    Some(format!("{folder}/{newest}"))
}

/// A photo scaled to fit `w` x `h` logical pixels, and the same in the real ones of the interface size `percent`
/// when that is not 100.
pub fn thumbnail(jpeg: &[u8], w: usize, h: usize, percent: i32) -> Option<(Image, Option<Image>)> {
    let image = jpeg_dec::decode(jpeg, 4096, 4096).ok()?;
    let mut tw = w;
    let mut th = (image.height() * w / image.width()).max(1);
    if th > h {
        th = h;
        tw = (image.width() * h / image.height()).max(1);
    }
    let px = |v: usize| realpx::px(v as i32, percent).max(1) as usize;
    let real = (percent != 100).then(|| scale::downscale(&image.frame(), px(tw), px(th)));
    Some((scale::downscale(&image.frame(), tw, th), real))
}

pub fn read(path: &str) -> Option<Vec<u8>> {
    fs::read_limited(path, 8 * 1024 * 1024).ok()
}
