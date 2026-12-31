//! The camera this window holds: which one, in which mode, what it shows and why it shows nothing. Every
//! frame is decoded here, in the app's process, on the interface thread: only the newest one is taken.

use alloc::string::String;
use alloc::vec::Vec;

use c3pixel::yuv::{self, Yuy2};
use c3pixel::{jpeg_dec, jpeg_enc, mjpeg};
use meokit::camera::{self, Camera, Error, Format, Info, Mode};
use meokit::sys;

/// The largest picture that is decoded (a mode with more pixels is not offered).
const MAX_W: u32 = 1920;
const MAX_H: u32 = 1080;
/// How often the cameras present are listed again (hot-plug).
const SCAN_MS: u32 = 1000;
/// How long a photo waits for a frame of its mode.
const SHOT_MS: u32 = 3000;
const PHOTO_QUALITY: u8 = 90;

/// Why there is no picture; `Live` when there is, or one is about to arrive.
#[derive(Clone, PartialEq, Eq)]
pub enum State {
    NoCamera,
    /// The id of the app that holds the camera.
    InUse(String),
    Off,
    /// The system stopped the stream (locked screen), or it failed: tried again at the next scan.
    Stopped,
    Live,
}

/// The last decoded frame, not mirrored.
#[derive(Default)]
pub struct Picture {
    pub pixels: Vec<u32>,
    pub width: usize,
    pub height: usize,
    /// Changes with every frame.
    pub version: u32,
}

struct Shot {
    /// The preview mode to go back to, when the photo needed another one.
    restore: Option<Mode>,
    since: u32,
}

/// What a photo attempt ended with.
pub enum Taken {
    /// One JPEG file.
    Photo(Vec<u8>),
    Failed(&'static str),
}

pub struct Session {
    pub cameras: Vec<Info>,
    /// Index into `cameras` of the chosen one.
    pub selected: usize,
    pub state: State,
    /// Sizes of the open camera, largest first.
    pub sizes: Vec<(u32, u32)>,
    pub size: usize,
    pub picture: Picture,
    open: Option<(u32, Camera)>,
    modes: Vec<Mode>,
    running: Option<Mode>,
    shot: Option<Shot>,
    scanned: Option<u32>,
}

/// The mode to stream a size in: YUY2 up to 640 x 480 (nothing to decode but the colors), JPEG above, where
/// uncompressed frames are too large for the bus.
fn preview_mode(modes: &[Mode], size: (u32, u32)) -> Option<Mode> {
    let wanted = if size.0 * size.1 <= 640 * 480 { Format::Yuy2 } else { Format::Mjpeg };
    let of_size = || modes.iter().filter(move |m| (m.width, m.height) == size);
    of_size().find(|m| m.format == wanted).or_else(|| of_size().next()).copied()
}

/// The camera's best mode: the most pixels, and of those the camera's own JPEG.
fn photo_mode(modes: &[Mode]) -> Option<Mode> {
    modes.iter().max_by_key(|m| (m.width * m.height, m.format == Format::Mjpeg)).copied()
}

impl Session {
    pub fn new() -> Session {
        Session {
            cameras: Vec::new(),
            selected: 0,
            state: State::NoCamera,
            sizes: Vec::new(),
            size: 0,
            picture: Picture::default(),
            open: None,
            modes: Vec::new(),
            running: None,
            shot: None,
            scanned: None,
        }
    }

    /// The mode that streams now.
    pub fn running(&self) -> Option<Mode> {
        self.running
    }

    pub fn can_shoot(&self) -> bool {
        self.running.is_some() && self.shot.is_none() && self.picture.width != 0
    }

    fn close(&mut self) {
        self.open = None;
        self.running = None;
        self.shot = None;
        self.modes.clear();
        self.sizes.clear();
        self.picture.width = 0;
    }

    /// List the cameras when it is time, and follow what changed.
    pub fn scan(&mut self) {
        let now = sys::now_ms();
        if self.scanned.is_some_and(|t| now.wrapping_sub(t) < SCAN_MS) {
            return;
        }
        self.scanned = Some(now);
        let chosen = self.cameras.get(self.selected).map(|c| c.id);
        self.cameras = camera::list();
        self.selected = self.cameras.iter().position(|c| Some(c.id) == chosen).unwrap_or(0);
        let here = self.cameras.get(self.selected).map(|c| c.id);
        if self.open.as_ref().is_some_and(|o| Some(o.0) != here) {
            self.close(); // unplugged
        }
        if self.cameras.is_empty() {
            self.close();
            self.state = State::NoCamera;
        } else if self.open.is_none() && self.state != State::Off {
            self.take();
        } else if self.state == State::Stopped {
            self.start();
        }
    }

    /// Another camera was chosen.
    pub fn choose(&mut self) {
        self.close();
        self.take();
    }

    /// Open the chosen camera and begin its preview.
    fn take(&mut self) {
        let Some(info) = self.cameras.get(self.selected) else { return };
        let (id, user) = (info.id, info.user.clone());
        match Camera::open(id) {
            Ok(cam) => {
                let mut modes = cam.modes().unwrap_or_default();
                modes.retain(|m| m.width <= MAX_W && m.height <= MAX_H);
                let mut sizes: Vec<(u32, u32)> = modes.iter().map(|m| (m.width, m.height)).collect();
                sizes.sort_by_key(|s| core::cmp::Reverse((s.0 * s.1, s.0)));
                sizes.dedup();
                self.size = sizes.iter().position(|&s| s == (640, 480)).unwrap_or(0);
                self.sizes = sizes;
                self.modes = modes;
                self.open = Some((id, cam));
                self.start();
            }
            Err(Error::Busy) => self.state = State::InUse(user),
            Err(Error::Denied) => self.state = State::Off,
            Err(Error::Gone) => self.state = State::NoCamera,
            Err(_) => self.state = State::Stopped,
        }
    }

    fn start_mode(&mut self, mode: Mode) -> bool {
        let Some((_, cam)) = self.open.as_mut() else { return false };
        match cam.start(&mode) {
            Ok(()) => {
                self.running = Some(mode);
                self.state = State::Live;
                true
            }
            Err(e) => {
                self.failed(e);
                false
            }
        }
    }

    /// Stream the chosen size.
    pub fn start(&mut self) {
        self.shot = None;
        self.running = None;
        if let Some(mode) = self.sizes.get(self.size).and_then(|&s| preview_mode(&self.modes, s)) {
            self.start_mode(mode);
        }
    }

    /// Stop streaming and keep the camera, while nobody can see the window.
    pub fn pause(&mut self) {
        if self.shot.is_none() && self.running.take().is_some() {
            if let Some((_, cam)) = self.open.as_mut() {
                cam.stop();
            }
        }
    }

    pub fn resume(&mut self) {
        if self.running.is_none() && self.open.is_some() && self.state == State::Live {
            self.start();
        }
    }

    fn failed(&mut self, e: Error) {
        self.running = None;
        self.shot = None;
        self.picture.width = 0;
        self.state = match e {
            Error::Denied => State::Off,
            Error::Gone => State::NoCamera,
            _ => State::Stopped,
        };
        if matches!(e, Error::Denied | Error::Gone) {
            self.close();
            self.scanned = None;
        }
    }

    /// Ask for a photo at the camera's best mode. It arrives from a later `poll`.
    pub fn shoot(&mut self) {
        if !self.can_shoot() {
            return;
        }
        let (Some(now), Some(best)) = (self.running, photo_mode(&self.modes)) else { return };
        let restore = (best != now).then_some(now);
        if restore.is_some() && !self.start_mode(best) {
            return;
        }
        self.shot = Some(Shot { restore, since: sys::now_ms() });
    }

    /// Take the newest frame, if there is one. `Some` when a photo that was asked for is done.
    pub fn poll(&mut self) -> Option<Taken> {
        let mode = self.running?;
        let (_, cam) = self.open.as_mut()?;
        let shooting = self.shot.is_some();
        let mut photo = None;
        match cam.frame(0) {
            Ok(Some(frame)) => {
                if shooting {
                    photo = Some(match jpeg_of(&mode, frame.data) {
                        Some(jpeg) => Taken::Photo(jpeg),
                        None => Taken::Failed("Bad frame from the camera"),
                    });
                }
                decode(&mode, frame.data, &mut self.picture);
            }
            Ok(None) => {
                if self.shot.as_ref().is_some_and(|s| sys::now_ms().wrapping_sub(s.since) > SHOT_MS) {
                    photo = Some(Taken::Failed("No frame from the camera"));
                }
            }
            Err(e) => {
                self.failed(e);
                return shooting.then_some(Taken::Failed("The camera stopped"));
            }
        }
        if photo.is_some() {
            if let Some(mode) = self.shot.take().and_then(|s| s.restore) {
                self.start_mode(mode);
            }
        }
        photo
    }
}

/// The frame as a JPEG file: a camera's own image is kept as it is (with the tables it left out added), so
/// nothing is lost; YUY2 pixels are encoded. Never mirrored.
fn jpeg_of(mode: &Mode, data: &[u8]) -> Option<Vec<u8>> {
    match mode.format {
        Format::Mjpeg => mjpeg::to_jpeg(data).ok().map(|j| j.into_owned()),
        Format::Yuy2 => {
            let src = Yuy2::packed(data, mode.width as usize, mode.height as usize).ok()?;
            jpeg_enc::encode(&jpeg_enc::Source::Yuy2(src), PHOTO_QUALITY, jpeg_enc::Subsampling::S422).ok()
        }
    }
}

/// Into `out`; a frame that cannot be decoded leaves the picture before it.
fn decode(mode: &Mode, data: &[u8], out: &mut Picture) {
    let (w, h) = (mode.width as usize, mode.height as usize);
    match mode.format {
        Format::Yuy2 => {
            let Ok(src) = Yuy2::packed(data, w, h) else { return };
            out.pixels.resize(w * h, 0);
            if yuv::to_xrgb_into(&src, false, &mut out.pixels).is_err() {
                return;
            }
            out.width = w;
            out.height = h;
        }
        Format::Mjpeg => {
            let Ok(image) = jpeg_dec::decode(data, MAX_W as usize, MAX_H as usize) else { return };
            out.width = image.width();
            out.height = image.height();
            out.pixels.clear();
            out.pixels.extend_from_slice(image.pixels());
        }
    }
    out.version = out.version.wrapping_add(1);
}
