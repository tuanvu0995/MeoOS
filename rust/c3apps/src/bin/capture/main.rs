//! Capture: screenshots of the screen, a window or an area (docs/apps/capture-design.md).
//!
//! The app has no window of its own that stays: a run is a chain of steps, each with the windows it needs.
//! `bar` is the floating control bar (Screen mode), `overlay` the covering window where an area is drawn or a
//! window picked, `count` the countdown, `thumb` the small picture shown after saving. Each step returns the
//! next one; the chain ends the app. `controls` draws the bar and its menu, for both kinds of window.
//!
//! The launch argument says where to start: `bar` (or none), `screen`, `area`. A second launch while the app
//! runs hands the argument over (`win::EV_OPEN`) and restarts the chain there.

#![no_std]
#![no_main]
extern crate alloc;

mod bar;
mod controls;
mod count;
mod menus;
mod overlay;
#[cfg(target_arch = "aarch64")]
mod record;
mod thumb;

use alloc::string::String;
use alloc::vec::Vec;
use c3pixel::{png, Frame};
use capture_core::name::{self, DateTime, Files, SaveTo};
use capture_core::Rect;
use meokit::capture::{self, Picture, Source};
use meokit::gfx::{Color, Surface};
use meokit::{fs, notify, sandbox, settings, theme, win};

/// `WIN_EV_SCALE` (include/win.h): the interface size changed. Each step then opens its windows anew.
pub const EV_SCALE: u8 = 23;

/// What is captured.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Mode {
    Screen,
    Window,
    Area,
}

/// The choices of the bar and its menu, kept in the settings store.
pub struct Choices {
    pub mode: Mode,
    pub save: SaveTo,
    /// Seconds to wait before the picture is taken: 0, 3 or 10.
    pub timer: u32,
    /// The last area that was captured.
    pub area: Option<Rect>,
    /// Record a video instead of taking a picture.
    pub video: bool,
}

impl Choices {
    fn load() -> Choices {
        Choices {
            mode: match settings::get_int("capture.mode", 0) {
                1 => Mode::Window,
                2 => Mode::Area,
                _ => Mode::Screen,
            },
            save: if settings::get_int("capture.save", 0) == 1 { SaveTo::Desktop } else { SaveTo::Screenshots },
            timer: match settings::get_int("capture.timer", 0) {
                3 => 3,
                10 => 10,
                _ => 0,
            },
            area: settings::get_string("capture.area").and_then(|t| capture_core::select::from_text(&t)),
            video: VIDEO && settings::get_int("capture.video", 0) == 1,
        }
    }

    pub fn store(&self) {
        settings::set_int("capture.mode", self.mode as i32);
        settings::set_int("capture.save", i32::from(self.save == SaveTo::Desktop));
        settings::set_int("capture.timer", self.timer as i32);
        settings::set_int("capture.video", i32::from(self.video));
        if let Some(a) = self.area {
            settings::set_string("capture.area", &capture_core::select::to_text(a));
        }
    }
}

/// Can this system record video? The encoder is built for ARM64 only so far.
pub const VIDEO: bool = cfg!(target_arch = "aarch64");

/// What is to be taken, once every choice is made.
pub enum Shot {
    Screen,
    Window(i32),
    /// An area, and the picture of the screen it was drawn on (used when there is no timer).
    Area(Rect, Option<Picture>),
}

/// The next step of the chain.
pub enum Step {
    Bar,
    Overlay,
    Take(Shot),
    Quit,
}

fn step_for(arg: Option<&str>) -> Step {
    match arg {
        Some("screen") => Step::Take(Shot::Screen),
        Some("area") => Step::Overlay,
        _ => Step::Bar,
    }
}

/// What every step does with an event that ends the app or restarts the chain.
pub fn common(ev: &win::Event) -> Option<Step> {
    match ev.kind {
        // the screen was locked: what was captured for the overlay must not be shown after unlocking
        win::EV_CLOSE | win::EV_SESSION => Some(Step::Quit),
        win::EV_OPEN => win::take_open().map(|args| step_for(args.first().map(String::as_str))),
        _ => None,
    }
}

/// A window of the app's own: no frame, no place of the display server's choosing.
pub struct Window(pub i32);

impl Window {
    pub fn open(x: i32, y: i32, w: i32, h: i32, flags: u32) -> Option<Window> {
        let opts = win::Opts { title: "Capture", pos: Some((x, y)), size: (w, h), flags: win::FRAMELESS | flags };
        win::create(&opts).map(Window)
    }

    /// The interface size the window is drawn at, in percent.
    pub fn percent(&self) -> i32 {
        Surface::of_window(self.0).map_or(100, |s| s.percent())
    }

    /// Draw a whole frame: `draw` paints into a buffer of the window's size, which is then shown at once, so
    /// the display server never sees a half drawn one. The drawing calls take logical pixels, `row_mut` gives
    /// real ones (docs/graphics/ui-scale.md).
    pub fn draw(&self, back: &mut Vec<u32>, draw: impl FnOnce(&mut Surface)) {
        let Some(mut front) = Surface::of_window(self.0) else { return };
        let (w, h) = front.real_size();
        back.resize((w * h) as usize, 0);
        let mut s = Surface::over(back, w, h);
        s.set_scale(front.percent());
        (s.w, s.h) = (front.w, front.h);
        draw(&mut s);
        s.copy_to(&mut front);
        win::present(self.0);
    }
}

impl Drop for Window {
    fn drop(&mut self) {
        win::close(self.0);
    }
}

/// A color of the theme made opaque: what the drawing calls of a surface take (0xAARRGGBB).
pub fn pixel(c: Color) -> u32 {
    c | 0xFF00_0000
}

/// Say that something went wrong. The only text the app shows.
fn failed(what: &str) {
    let _ = notify::notify("Capture", what);
}

pub fn explain(e: capture::Error) -> &'static str {
    match e {
        capture::Error::Denied => "The screen may not be captured",
        capture::Error::Locked => "Not while the system asks for a password",
        capture::Error::NoWindow => "That window cannot be captured",
        _ => "The screen could not be captured",
    }
}

pub struct Disk;

impl Files for Disk {
    fn exists(&self, path: &str) -> bool {
        fs::exists(path)
    }
    fn create_dir(&mut self, path: &str) -> bool {
        fs::create_dir(path).is_ok()
    }
}

/// Write the picture as a PNG and return its path.
fn save(picture: &Picture, to: SaveTo) -> Result<String, &'static str> {
    let now = settings::time_text().and_then(|t| DateTime::from_text(&t));
    // without a clock the name still has to be free: `prepare` numbers it
    let now = now.unwrap_or(DateTime { year: 1970, month: 1, day: 1, hour: 0, minute: 0, second: 0 });
    let path = name::prepare(&mut Disk, &sandbox::home_dir(), to, &now).map_err(|_| "No folder to save to")?;
    let (w, h) = (picture.w as usize, picture.h as usize);
    let frame = Frame::new(&picture.px, w, h, w).ok_or("The picture is empty")?;
    let data = png::encode(&frame).map_err(|_| "The picture is too large")?;
    fs::write(&path, &data).map_err(|_| "The picture could not be saved")?;
    Ok(path)
}

/// Wait if a timer is set, take the picture, save it and show the thumbnail.
fn take(shot: Shot, choices: &Choices) -> Step {
    if choices.timer > 0 {
        if let Some(step) = count::run(choices.timer) {
            return step;
        }
    }
    #[cfg(target_arch = "aarch64")]
    if choices.video {
        let source = match shot {
            Shot::Screen => Source::Screen,
            Shot::Window(id) => Source::Window(id),
            Shot::Area(r, _) => Source::Rect(r.x, r.y, r.w, r.h),
        };
        return record::run(source, choices);
    }
    let result = match shot {
        Shot::Screen => capture::capture(Source::Screen),
        Shot::Window(id) => capture::capture(Source::Window(id)),
        // without a timer the area is cut from the picture it was drawn on
        Shot::Area(r, Some(screen)) if choices.timer == 0 => {
            let (w, h) = (screen.w as usize, screen.h as usize);
            let cut = Frame::new(&screen.px, w, h, w)
                .and_then(|f| f.crop(c3pixel::Rect::new(r.x, r.y, r.w, r.h)));
            match cut {
                Some(i) => Ok(Picture { w: i.width() as i32, h: i.height() as i32, px: i.pixels().to_vec() }),
                None => Err(capture::Error::Bad),
            }
        }
        Shot::Area(r, _) => capture::capture(Source::Rect(r.x, r.y, r.w, r.h)),
    };
    let picture = match result {
        Ok(p) => p,
        Err(e) => {
            failed(explain(e));
            return Step::Quit;
        }
    };
    match save(&picture, choices.save) {
        Ok(path) => thumb::run(&picture, &path),
        Err(what) => {
            failed(what);
            Step::Quit
        }
    }
}

fn run(args: Vec<String>) {
    theme::refresh();
    let mut choices = Choices::load();
    let mut step = step_for(args.get(1).map(String::as_str));
    // the shortcuts that act at once take a picture, whatever the bar was last left at
    if matches!(args.get(1).map(String::as_str), Some("screen" | "area")) {
        choices.video = false;
    }
    loop {
        step = match step {
            Step::Bar => bar::run(&mut choices),
            Step::Overlay => overlay::run(&mut choices),
            Step::Take(shot) => take(shot, &choices),
            Step::Quit => return,
        };
    }
}

meokit::app!(run);
