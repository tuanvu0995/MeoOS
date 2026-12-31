//! Album pictures. A picture comes from a song (the one it carries) or from a picture file beside it, and both are
//! untrusted: they are decoded by helper processes without any permission, which `thumbs` drives. One answers for
//! songs (`music --previews`, the work of `rust/song-helper`), one for picture files (`music --previews pictures`). Until a picture is there, and where there is none, the tile of an album
//! without one is shown.

use alloc::collections::BTreeMap;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use core::cell::RefCell;

use meokit::fs::{self, File, Mode, Seek};
use meokit::process::{Child, Command, Stdio};
use meokit::sys;
use meokit::ui::theme::RADIUS;
use meokit::ui::{Rect, Ui};
use thumbs::driver::{Driver, Files, Helper, Io, Spawn};
use thumbs::{Client, Key, Kind, State};

use super::draw::corner;

/// The longest side asked for: the largest cover of the design.
const SIDE: u16 = 128;
/// Memory for decoded pictures (64 KB each at most) and for the ones scaled to the size they are shown at.
const CACHE_BYTES: usize = 4 << 20;
const SCALED_MAX: usize = 96;

struct Running(Child);

fn moved(r: meokit::process::Result<usize>) -> Io {
    match r {
        Ok(n) => Io::Moved(n),
        Err(e) if e.would_block() => Io::WouldBlock,
        Err(_) => Io::Broken,
    }
}

impl Helper for Running {
    fn write(&mut self, data: &[u8]) -> Io {
        self.0.stdin.as_mut().map_or(Io::Broken, |p| moved(p.write(data)))
    }
    fn read(&mut self, buf: &mut [u8]) -> Io {
        self.0.stdout.as_mut().map_or(Io::Broken, |p| moved(p.read(buf)))
    }
    fn end(&mut self) {
        let _ = self.0.kill();
        let _ = self.0.wait();
    }
}

/// Starts the helper of one kind of request.
struct Start {
    pictures: bool,
}

impl Spawn for Start {
    type Helper = Running;
    fn spawn(&mut self) -> Option<Running> {
        let mut c = Command::new("music");
        c.arg("--previews");
        if self.pictures {
            c.arg("pictures");
        }
        c.no_permissions().stdin(Stdio::Piped).stdout(Stdio::Piped).stderr(Stdio::Null);
        let mut child = c.spawn().ok()?;
        child.stdin.as_mut()?.set_nonblocking(true).ok()?;
        child.stdout.as_mut()?.set_nonblocking(true).ok()?;
        Some(Running(child))
    }
}

#[derive(Default)]
struct Disk(Option<File>);

impl Files for Disk {
    fn load(&mut self, key: &Key) -> Option<Vec<u8>> {
        fs::read_max(&key.path, thumbs::protocol::FILE_MAX).ok()
    }
    fn open(&mut self, key: &Key) -> Option<u64> {
        let mut file = File::open(&key.path, Mode::Read).ok()?;
        let len = file.seek(Seek::End(0)).ok()?;
        self.0 = Some(file);
        Some(len)
    }
    fn read(&mut self, pos: u64, buf: &mut [u8]) -> Option<usize> {
        let file = self.0.as_mut()?;
        file.seek(Seek::Start(pos)).ok()?;
        let mut done = 0;
        while done < buf.len() {
            match file.read(&mut buf[done..]).ok()? {
                0 => break,
                n => done += n,
            }
        }
        Some(done)
    }
}

/// A song that stands for a cover: its path, size and the cover number of the library.
pub struct Source {
    pub path: String,
    pub size: u64,
    pub cover: u64,
}

/// One helper and what this frame wants from it.
struct Line {
    driver: Driver<Start>,
    files: Disk,
    wanted: Vec<Key>,
}

impl Line {
    fn new(pictures: bool) -> Line {
        Line { driver: Driver::new(Client::new(CACHE_BYTES), Start { pictures }), files: Disk::default(), wanted: Vec::new() }
    }

    /// Returns (something was finished, something is still to do).
    fn work(&mut self, now: u64) -> (bool, bool) {
        self.driver.client.want(self.wanted.iter().cloned());
        let finished = self.driver.pump(now, &mut self.files);
        let busy = self.driver.busy();
        if !busy {
            self.driver.stop(); // no process waits around for the next picture
        }
        (finished, busy)
    }
}

struct Inner {
    songs: Line,
    pictures: Line,
    /// Pictures at the size they are drawn at, by cover number and side.
    scaled: BTreeMap<(u64, i32), Vec<u32>>,
    /// The picture file beside the songs of a cover that they do not carry themselves.
    beside: BTreeMap<u64, Option<Key>>,
}

pub struct Covers(RefCell<Inner>);

/// The picture file in the folder of `song` that is its cover.
fn picture_beside(song: &str) -> Option<Key> {
    let folder = fs::parent(song);
    let entries = fs::read_dir(&folder).ok()?;
    let (_, e) = entries
        .iter()
        .filter(|e| !e.is_dir)
        .filter_map(|e| Some((songfile::cover_rank(&e.name)?, e)))
        .min_by_key(|(rank, _)| *rank)?;
    let path = fs::join(&folder, &e.name);
    Some(Key { path, size: u64::from(e.size), stamp: 0, max_side: SIDE, kind: Kind::Picture })
}

/// A `side` x `side` square from the middle of a picture, each pixel the mean of those it covers.
fn square(pixels: &[u32], width: usize, height: usize, side: usize) -> Vec<u32> {
    let crop = width.min(height);
    let (left, top) = ((width - crop) / 2, (height - crop) / 2);
    let mut out = Vec::with_capacity(side * side);
    for y in 0..side {
        let y0 = top + y * crop / side;
        let y1 = (top + (y + 1) * crop / side).max(y0 + 1);
        for x in 0..side {
            let x0 = left + x * crop / side;
            let x1 = (left + (x + 1) * crop / side).max(x0 + 1);
            let (mut r, mut g, mut b) = (0u32, 0u32, 0u32);
            for row in y0..y1 {
                for &p in &pixels[row * width + x0..row * width + x1] {
                    r += p >> 16 & 0xFF;
                    g += p >> 8 & 0xFF;
                    b += p & 0xFF;
                }
            }
            let n = ((y1 - y0) * (x1 - x0)) as u32;
            out.push((r / n) << 16 | (g / n) << 8 | b / n);
        }
    }
    out
}

/// Paints the four corners outside a circle of `RADIUS` with the colour behind the picture.
fn round(ui: &mut Ui, r: Rect, behind: u32, corners: u8) {
    for dy in 0..RADIUS {
        for dx in 0..RADIUS {
            // the centre of the pixel against the centre of the corner's circle, in half pixels
            let (cx, cy) = (2 * (RADIUS - dx) - 1, 2 * (RADIUS - dy) - 1);
            if cx * cx + cy * cy > 4 * RADIUS * RADIUS {
                let (right, bottom) = (r.x + r.w - 1 - dx, r.y + r.h - 1 - dy);
                for (bit, x, y) in [
                    (corner::TOP_LEFT, r.x + dx, r.y + dy),
                    (corner::TOP_RIGHT, right, r.y + dy),
                    (corner::BOTTOM_LEFT, r.x + dx, bottom),
                    (corner::BOTTOM_RIGHT, right, bottom),
                ] {
                    if corners & bit != 0 {
                        ui.canvas().cell(x, y, 1, 1, behind);
                    }
                }
            }
        }
    }
}

impl Covers {
    pub fn new() -> Covers {
        Covers(RefCell::new(Inner {
            songs: Line::new(false),
            pictures: Line::new(true),
            scaled: BTreeMap::new(),
            beside: BTreeMap::new(),
        }))
    }

    pub fn start_frame(&self) {
        let inner = &mut *self.0.borrow_mut();
        inner.songs.wanted.clear();
        inner.pictures.wanted.clear();
    }

    /// The picture of `source` as a square of `side` pixels, when it is there; asks for it when it is not.
    fn scaled(inner: &mut Inner, source: &Source, side: i32) -> Option<(u64, i32)> {
        if source.cover == 0 {
            return None;
        }
        let at = (source.cover, side);
        if !inner.scaled.contains_key(&at) {
            let song =
                Key { path: source.path.to_string(), size: source.size, stamp: 0, max_side: SIDE, kind: Kind::Media };
            inner.songs.wanted.push(song.clone());
            let mut state = inner.songs.driver.client.get(&song);
            if state == State::NoPicture {
                // the song carries none: the picture file of its folder
                let beside = inner.beside.entry(source.cover).or_insert_with(|| picture_beside(&source.path));
                let beside = beside.clone()?;
                inner.pictures.wanted.push(beside.clone());
                state = inner.pictures.driver.client.get(&beside);
            }
            let State::Ready { picture, .. } = state else { return None };
            let image = &picture.image;
            let pixels = square(image.pixels(), image.width(), image.height(), side.max(1) as usize);
            if inner.scaled.len() >= SCALED_MAX {
                inner.scaled.clear();
            }
            inner.scaled.insert(at, pixels);
        }
        Some(at)
    }

    /// Draws the picture of `source` in the square `r`, over the background `behind`. False while there is none:
    /// the caller draws its tile.
    pub fn draw(&self, ui: &mut Ui, r: Rect, source: &Source, behind: u32, corners: u8) -> bool {
        let inner = &mut *self.0.borrow_mut();
        let Some(at) = Covers::scaled(inner, source, r.w) else { return false };
        let Some(pixels) = inner.scaled.get(&at) else { return false };
        // the version stands for the pixels in the hash of the frame
        ui.canvas().blit(r.x, r.y, r.w, r.w, pixels, (source.cover as u32) ^ (r.w as u32) << 20);
        round(ui, r, behind, corners);
        true
    }

    /// The pixels of the picture at `side`, for use outside the window.
    pub fn pixels(&self, source: &Source, side: i32) -> Option<Vec<u32>> {
        let inner = &mut *self.0.borrow_mut();
        let at = Covers::scaled(inner, source, side)?;
        inner.scaled.get(&at).cloned()
    }

    /// Moves the helpers on; call after what is wanted was asked for. Returns (a picture arrived, something is
    /// still to wait for).
    pub fn work(&self) -> (bool, bool) {
        let inner = &mut *self.0.borrow_mut();
        let now = u64::from(sys::now_ms());
        let (songs, pictures) = (inner.songs.work(now), inner.pictures.work(now));
        (songs.0 || pictures.0, songs.1 || pictures.1)
    }
}
