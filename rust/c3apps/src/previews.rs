//! Thumbnails for the icon view of a folder: pictures, videos (with a small play mark) and the covers that
//! songs carry. The program that shows them decodes nothing: helper processes without any permission do
//! (docs/apps/images.md, "Previews"), driven by `thumbs`.
//!
//! In every frame: `begin`, then `draw` for each item that is drawn, then `work`. Only what was drawn is asked
//! for, in the order drawn, so what is scrolled away or belongs to a folder that was left is not asked for any
//! more. Helpers start when there is first something to ask, stop after a while with nothing to do, and one
//! that keeps failing is given up until another folder is shown.

use crate::assoc_rules::{self, VIDEO};
use crate::files_rules::{kind, Kind as FileKind};
use alloc::collections::BTreeMap;
use alloc::rc::Rc;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use core::cell::Cell;
use meokit::fs::{self, File, Mode, Seek};
use meokit::gfx::{Color, Surface};
use meokit::process::{Child, Command, Stdio};
use meokit::sys;
use meokit::ui::{theme, Rect, Ui};
use thumbs::driver::{Driver, Files, Helper, Io, Spawn};
use thumbs::protocol::FILE_MAX;
use thumbs::{Client, Details, Key, Kind, Media, Picture, State};

/// A helper: the program and its arguments.
type Program = (&'static str, &'static [&'static str]);
/// For picture files. System Settings has this mode on every architecture (Music only where it is built);
/// Photos' own helper can take its place here.
const PICTURES: Program = ("prefs", &["--previews"]);
const SONGS: Program = ("music", &["--previews"]);
const VIDEOS: Program = ("video", &["--previews"]);

/// Memory for the finished thumbnails of one helper (16 KB each at most).
const CACHE_BYTES: usize = 4 << 20;
/// A helper with nothing to do for this long is ended.
const IDLE_MS: u32 = 10_000;
/// The pipes are looked at this often while something is awaited.
const PUMP_MS: u32 = 20;
/// After this many helpers that failed, or could not be started, no more is tried in this folder.
const MAX_FAILURES: u32 = 3;
/// The mark on the thumbnail of a video, from its edges.
const MARK_INSET: i32 = 2;

/// What the driver, its helper and the line share.
#[derive(Default)]
struct Health {
    failures: Cell<u32>,
    running: Cell<bool>,
    /// The helper is being ended on purpose: that is no failure.
    ending: Cell<bool>,
}

struct Running(Child, Rc<Health>);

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
        // ended by the driver: the helper crashed, hung or said what makes no sense
        if !self.1.ending.get() {
            self.1.failures.set(self.1.failures.get() + 1);
        }
        self.1.running.set(false);
        let _ = self.0.kill();
        let _ = self.0.wait();
    }
}

struct Start(Program, Rc<Health>);

impl Start {
    fn child(&self) -> Option<Child> {
        let (program, args) = self.0;
        let mut command = Command::new(program);
        command.args(args.iter().copied());
        command.no_permissions().stdin(Stdio::Piped).stdout(Stdio::Piped).stderr(Stdio::Null);
        let mut child = command.spawn().ok()?;
        let ready = child.stdin.as_mut().is_some_and(|p| p.set_nonblocking(true).is_ok())
            && child.stdout.as_mut().is_some_and(|p| p.set_nonblocking(true).is_ok());
        if !ready {
            let _ = child.kill();
            let _ = child.wait();
            return None;
        }
        Some(child)
    }
}

impl Spawn for Start {
    type Helper = Running;
    fn spawn(&mut self) -> Option<Running> {
        if self.1.failures.get() >= MAX_FAILURES {
            return None;
        }
        match self.child() {
            Some(child) => {
                self.1.running.set(true);
                Some(Running(child, self.1.clone()))
            }
            None => {
                self.1.failures.set(self.1.failures.get() + 1);
                None
            }
        }
    }
}

/// Open a file to make a preview of, also through a symbolic link, but only a regular one: a link may lead to a
/// device, which could block the program or act on being opened.
fn open_regular(path: &str) -> Option<File> {
    let regular = |m: fs::Metadata| !m.is_dir && !m.is_device;
    if !fs::followed_metadata(path).is_ok_and(regular) {
        return None;
    }
    let file = File::open(path, Mode::Read).ok()?;
    // asked again of what was opened: the name may lead elsewhere by now
    file.metadata().is_ok_and(regular).then_some(file)
}

/// Fill `buf` unless the file ends first.
fn fill(file: &mut File, buf: &mut [u8]) -> Option<usize> {
    let mut done = 0;
    while done < buf.len() {
        match file.read(&mut buf[done..]).ok()? {
            0 => break,
            n => done += n,
        }
    }
    Some(done)
}

#[derive(Default)]
struct Disk(Option<File>);

impl Files for Disk {
    fn load(&mut self, key: &Key) -> Option<Vec<u8>> {
        let mut file = open_regular(&key.path)?;
        let len = usize::try_from(file.metadata().ok()?.size).ok()?.min(FILE_MAX);
        let mut data = Vec::new();
        data.try_reserve_exact(len).ok()?;
        data.resize(len, 0);
        let read = fill(&mut file, &mut data)?;
        data.truncate(read);
        Some(data)
    }
    fn open(&mut self, key: &Key) -> Option<u64> {
        let mut file = open_regular(&key.path)?;
        let len = file.seek(Seek::End(0)).ok()?;
        self.0 = Some(file);
        Some(len)
    }
    fn read(&mut self, pos: u64, buf: &mut [u8]) -> Option<usize> {
        let file = self.0.as_mut()?;
        file.seek(Seek::Start(pos)).ok()?;
        fill(file, buf)
    }
}

/// One helper and what this frame wants from it.
struct Line {
    driver: Driver<Start>,
    health: Rc<Health>,
    files: Disk,
    wanted: Vec<Key>,
    /// When there was last something to do.
    busy_at: u32,
}

impl Line {
    fn new(program: Program) -> Line {
        let health = Rc::new(Health::default());
        let driver = Driver::new(Client::new(CACHE_BYTES), Start(program, health.clone()));
        Line { driver, health, files: Disk::default(), wanted: Vec::new(), busy_at: 0 }
    }

    fn stop(&mut self) {
        self.health.ending.set(true);
        self.driver.stop();
        self.health.ending.set(false);
        self.files = Disk::default(); // the last media file is not held open
    }

    /// Ask for what is wanted; a frame is asked for as long as something is to come.
    fn work(&mut self, ui: &mut Ui, now: u32) {
        let given_up = self.health.failures.get() >= MAX_FAILURES;
        if given_up {
            self.wanted.clear();
        }
        self.driver.client.want(self.wanted.iter().cloned());
        if self.driver.pump(u64::from(now), &mut self.files) {
            ui.request_frame();
        }
        if self.health.failures.get() >= MAX_FAILURES && !given_up {
            self.stop(); // the request under way is not waited for
            ui.request_frame();
        } else if self.driver.busy() {
            self.busy_at = now;
            ui.request_frame_in(PUMP_MS);
        } else if self.health.running.get() {
            let idle = now.wrapping_sub(self.busy_at);
            if idle >= IDLE_MS {
                self.stop();
            } else {
                ui.request_frame_in(IDLE_MS - idle);
            }
        }
    }
}

/// What `Previews::look` tells.
pub struct Look<'a> {
    pub state: State<'a>,
    /// The size of the picture or of the video's frames, when known.
    pub original: Option<(u32, u32)>,
    /// What a song or video says about itself.
    pub media: Option<&'a Media>,
}

pub struct Previews {
    pictures: Line,
    songs: Line,
    videos: Line,
    /// The folder shown, and the number of times it was read.
    dir: String,
    read: u32,
    /// When each file that was drawn last changed: asked once for a reading of the folder.
    stamps: BTreeMap<String, u64>,
}

impl Default for Previews {
    fn default() -> Previews {
        Previews::new()
    }
}

pub fn is_video(name: &str) -> bool {
    assoc_rules::apps_for(name, |_| true).first().is_some_and(|app| app.program == VIDEO.program)
}

/// A number that changes with what a thumbnail is drawn from and on.
fn version(path: &str, size: u64, stamp: u64, under: Color) -> u32 {
    let mut h = 0x811c_9dc5u32;
    for b in path.bytes().chain(size.to_le_bytes()).chain(stamp.to_le_bytes()).chain(under.to_le_bytes()) {
        h = (h ^ u32::from(b)).wrapping_mul(0x0100_0193);
    }
    h
}

/// The pixels of a picture as they are blitted, with what is transparent over `under`.
pub fn flatten(picture: &Picture, under: Color) -> Vec<u32> {
    picture.image.pixels().iter().map(|&p| if picture.alpha { over(p, under) } else { p & 0xFF_FFFF }).collect()
}

/// The design's 2 px corners of a picture of `w` by `h` pixels on `under`.
pub fn round_corners(px: &mut [u32], w: i32, h: i32, under: Color) {
    if w > 0 && h > 0 && px.len() >= (w * h) as usize {
        for i in [0, w - 1, (h - 1) * w, h * w - 1] {
            px[i as usize] = under & 0xFF_FFFF;
        }
    }
}

/// `p` of alpha 0 to 255 over `under`.
fn over(p: u32, under: u32) -> u32 {
    let a = p >> 24;
    let channel = |shift: u32| ((p >> shift & 0xFF) * a + (under >> shift & 0xFF) * (255 - a)) / 255;
    channel(16) << 16 | channel(8) << 8 | channel(0)
}

impl Previews {
    pub fn new() -> Previews {
        Previews {
            pictures: Line::new(PICTURES),
            songs: Line::new(SONGS),
            videos: Line::new(VIDEOS),
            dir: String::new(),
            read: 0,
            stamps: BTreeMap::new(),
        }
    }

    /// Start a frame that shows `dir`, read for the `read`th time.
    pub fn begin(&mut self, dir: &str, read: u32) {
        let another = self.dir != dir;
        if another || self.read != read {
            self.dir = dir.to_string();
            self.read = read;
            self.stamps.clear();
        }
        for line in [&mut self.pictures, &mut self.songs, &mut self.videos] {
            line.wanted.clear();
            if another {
                line.health.failures.set(0);
            }
        }
    }

    /// Stop the helpers, so that none of them holds a file open. They start again when something is asked for.
    pub fn release(&mut self) {
        for line in [&mut self.pictures, &mut self.songs, &mut self.videos] {
            line.wanted.clear();
            line.stop();
        }
    }

    /// Forget when files changed, to ask again: something may have been written into one.
    pub fn look_again(&mut self) {
        self.stamps.clear();
    }

    /// Which helper a file is for, if any has something to show of it.
    fn line(&mut self, name: &str, size: u64) -> Option<(&mut Line, Kind)> {
        if is_video(name) {
            return Some((&mut self.videos, Kind::Media));
        }
        match kind(name) {
            FileKind::Picture if size <= FILE_MAX as u64 => Some((&mut self.pictures, Kind::Picture)),
            FileKind::Music => Some((&mut self.songs, Kind::Media)),
            _ => None,
        }
    }

    fn key(&mut self, name: &str, size: u64, max_side: u16, kind: Kind) -> Key {
        let path = fs::join(&self.dir, name);
        let stamp = match self.stamps.get(name) {
            Some(&s) => s,
            None => {
                let (seconds, nanos) = fs::followed_modified(&path).unwrap_or_default();
                let s = (seconds as u64).wrapping_mul(1_000_000_000).wrapping_add(u64::from(nanos));
                self.stamps.insert(name.to_string(), s);
                s
            }
        };
        Key { path, size, stamp, max_side, kind }
    }

    /// What is known of the file `name` with a picture of at most `max_side` px, asked before everything else.
    /// `None`: no helper has anything to show of it, or its helper is given up.
    pub fn look(&mut self, name: &str, size: u64, max_side: u16) -> Option<Look<'_>> {
        let (_, wanted_kind) = self.line(name, size)?;
        let key = self.key(name, size, max_side, wanted_kind);
        let (line, _) = self.line(name, size)?;
        if line.health.failures.get() >= MAX_FAILURES {
            return None;
        }
        line.wanted.insert(0, key.clone());
        let client = &line.driver.client;
        Some(Look { state: client.get(&key), original: client.original(&key), media: client.media(&key) })
    }

    /// What the picture file `name` of `size` bytes says about itself, read by the picture helper. `None`
    /// while there is no answer and when none can be had. Ask in every frame, between `begin` and `work`.
    pub fn details(&mut self, name: &str, size: u64) -> Option<&Details> {
        let (_, Kind::Picture) = self.line(name, size)? else { return None };
        let key = self.key(name, size, 0, Kind::Details);
        if self.pictures.health.failures.get() >= MAX_FAILURES {
            return None;
        }
        self.pictures.wanted.push(key.clone());
        self.pictures.driver.client.details(&key)
    }

    /// Draw the thumbnail of the file `name` of `size` bytes in the square `tile`, over `under`. False while
    /// there is none: the caller draws its icon.
    pub fn draw(&mut self, surf: &mut Surface, name: &str, size: u64, tile: Rect, under: Color) -> bool {
        let video = is_video(name);
        let Some((_, wanted_kind)) = self.line(name, size) else { return false };
        let key = self.key(name, size, tile.w as u16, wanted_kind);
        let Some((line, _)) = self.line(name, size) else { return false };
        let stamp = key.stamp;
        let drawn = match line.driver.client.get(&key) {
            State::Ready { picture, .. } => {
                let image = &picture.image;
                let (w, h) = (image.width() as i32, image.height() as i32);
                if w > 0 && h > 0 && w <= tile.w && h <= tile.h {
                    let (x, y) = (tile.x + (tile.w - w) / 2, tile.y + (tile.h - h) / 2);
                    let mut px = flatten(picture, under);
                    round_corners(&mut px, w, h, under);
                    surf.blit(x, y, w, h, &px, version(&key.path, size, stamp, under));
                    if video {
                        let (side, glyph) = if tile.w > 32 { (16, 12) } else { (12, 10) };
                        let (mx, my) = (x + w - side - MARK_INSET, y + h - side - MARK_INSET);
                        surf.rrect(mx, my, side, side, 2, theme::icon_dark());
                        surf.icon(glyph, "play", mx + (side - glyph) / 2, my + (side - glyph) / 2, theme::icon_light());
                    }
                    true
                } else {
                    false
                }
            }
            _ => false,
        };
        line.wanted.push(key);
        drawn
    }

    /// Call after the frame was drawn.
    pub fn work(&mut self, ui: &mut Ui) {
        let now = sys::now_ms();
        for line in [&mut self.pictures, &mut self.songs, &mut self.videos] {
            line.work(ui, now);
        }
    }
}
