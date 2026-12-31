//! What the front part does with paths: it opens the film, reads subtitle files as bytes, and keeps the volume.

use crate::view::{AROUND, EDGE, SMALLEST};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use c3container::subtitle;
use meokit::fs::{self, File, Mode};
use meokit::{sandbox, win};
use video_core::resume::{Film, Positions};
use video_core::wire::NAME_MAX;
use video_core::Volume;

/// The list of where films were left takes at most this much.
const POSITIONS_MAX: usize = 64 << 10;

/// A film's file as it was when it was opened: what its position is remembered under.
pub struct Source {
    pub path: String,
    size: u64,
    modified: i64,
}

impl Source {
    pub fn of(path: &str, film: &File) -> Source {
        let size = film.metadata().map_or(0, |m| m.size);
        let modified = fs::modified(path).map_or(0, |m| m.0);
        Source { path: String::from(path), size, modified }
    }

    fn film(&self) -> Film<'_> {
        Film { path: &self.path, size: self.size, modified: self.modified }
    }

    /// Where this film was left, in milliseconds.
    pub fn position(&self) -> u32 {
        load_positions().start(&self.film())
    }

    /// Remember where the film is. The list is read anew each time: another window of the app may have written it.
    pub fn remember(&self, at_ms: u32, total_ms: u32) {
        let mut list = load_positions();
        if list.note(&self.film(), at_ms, total_ms) {
            // through a temporary file and a rename: it is whole or old
            let _ = fs::save(&format!("{}/positions", data_folder()), list.save().as_bytes());
        }
    }
}

fn load_positions() -> Positions {
    let stored = fs::read_limited(&format!("{}/positions", data_folder()), POSITIONS_MAX).ok();
    stored.map_or_else(Positions::default, |s| Positions::parse(&String::from_utf8_lossy(&s)))
}

/// A path given to the program as an absolute one; a relative one is taken from `folder`.
pub fn absolute(typed: &str, folder: &str) -> String {
    let typed = typed.trim();
    if typed.starts_with('/') {
        String::from(typed)
    } else {
        fs::join(folder, typed)
    }
}

pub fn open(path: &str) -> Option<File> {
    File::open(path, Mode::Read).ok()
}

/// The bytes of a subtitle file and its name, as far as the message to the player takes one.
pub fn subtitles(path: &str) -> fs::Result<(String, Vec<u8>)> {
    let content = fs::read_limited(path, subtitle::MAX_FILE as usize)?;
    let name = fs::file_name(path);
    let mut end = name.len().min(NAME_MAX);
    while !name.is_char_boundary(end) {
        end -= 1;
    }
    Ok((String::from(&name[..end]), content))
}

/// A .srt or .vtt file beside the film with the same name.
pub fn subtitles_beside(path: &str) -> Option<(String, Vec<u8>)> {
    let stem = path.rfind('.').filter(|&i| i > path.rfind('/').unwrap_or(0)).map_or(path, |i| &path[..i]);
    ["srt", "vtt"].iter().find_map(|extension| subtitles(&format!("{stem}.{extension}")).ok())
}

/// The content size of the window for a film: as large as it is, or as fits on the screen.
pub fn window_size((w, h): (u32, u32)) -> (i32, i32) {
    let screen = win::screen_size();
    let (mw, mh) = ((screen.0 - AROUND.0).max(SMALLEST.0), (screen.1 - AROUND.1).max(SMALLEST.1));
    let (mut w, mut h) = (w.min(1 << 16) as i32, h.min(1 << 16) as i32);
    if w > mw || h > mh {
        let (fw, fh) = c3video::fit(w as usize, h as usize, mw as usize, mh as usize);
        (w, h) = (fw as i32, fh as i32);
    }
    (w.max(SMALLEST.0) + 2 * EDGE, h.max(SMALLEST.1))
}

/// The app's folder for its own state, made if it is not there.
fn data_folder() -> String {
    let home = sandbox::home_dir();
    let home = home.trim_end_matches('/');
    let data = format!("{home}/.appdata/video");
    for dir in [format!("{home}/.appdata"), data.clone()] {
        let _ = fs::create_dir(&dir);
    }
    data
}

pub fn load_volume() -> Volume {
    let stored = fs::read_limited(&format!("{}/volume", data_folder()), 16).ok();
    stored.map_or_else(Volume::default, |s| Volume::load(&String::from_utf8_lossy(&s)))
}

pub fn save_volume(volume: Volume) {
    let _ = fs::save(&format!("{}/volume", data_folder()), volume.save().as_bytes());
}
