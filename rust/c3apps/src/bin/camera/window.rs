//! The window: a toolbar (camera, size, Mirror), the preview, the capture strip and the status bar.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

use c3apps::{app_names, realpx};
use c3pixel::Image;
use meokit::gfx::{font_height, text_width, Font, Surface, ICON12};
use meokit::ui::{self, key, theme, Rect, Ui};
use meokit::{sys, windows};

use crate::photos;
use crate::session::{Session, State, Taken};

const WIDTH: i32 = 580;
const HEIGHT: i32 = 524;
const MIN_WIDTH: i32 = 360;
const MIN_HEIGHT: i32 = 320;
/// How often a running stream is asked for its next frame.
const FRAME_MS: u32 = 15;
const IDLE_MS: u32 = 500;
const FLASH_MS: u32 = 120;
/// The icon over the line that says why there is no picture.
const STATE_ICON: i32 = 28;
/// How long a failure stays in the status bar before the mode is back.
const ERROR_MS: u32 = 5000;

struct Thumbnail {
    path: String,
    /// In logical pixels, one for each it takes of the window.
    image: Image,
    /// In real pixels, at another interface size than 100 %.
    real: Option<Image>,
    version: u32,
}

struct App {
    session: Session,
    mirror: bool,
    thumb: Option<Thumbnail>,
    /// The interface size the thumbnail was made for, in percent; 0 before the first frame.
    percent: i32,
    /// What failed, and when.
    error: Option<(String, u32)>,
    flashed: Option<u32>,
}

/// How far the focus ring of a picture button reaches into its picture: the ring lies one border inside the button's
/// edge, and its corners are round.
const RING_RIM: i32 = theme::RADIUS - theme::BORDER;

/// The part `inner` of `image`, which holds the real pixels of `place`, drawn one for one.
fn sharp(canvas: &mut Surface, image: &Image, place: Rect, inner: Rect, version: u32) {
    if inner.w <= 0 || inner.h <= 0 {
        return;
    }
    let percent = canvas.percent();
    let (whole, part) = (realpx::area(place, percent), realpx::area(inner, percent));
    let (dx, dy) = (part.x - whole.x, part.y - whole.y);
    let (iw, ih) = (image.width() as i32, image.height() as i32);
    realpx::paint(canvas, inner, theme::picture_bg(), version, |s, (left, top)| {
        // rounding its edges can make the place one pixel larger than the picture: the last one twice
        s.paint(left, top, part.w, part.h, version, |row, from, out| {
            let line = &image.pixels()[((row + dy).min(ih - 1) * iw) as usize..][..iw as usize];
            for (i, px) in out.iter_mut().enumerate() {
                *px = line[(dx + from + i as i32).min(iw - 1) as usize];
            }
        });
    });
}

/// The largest thumbnail: what the strip has room for, 4:3.
fn thumb_box() -> (i32, i32) {
    let h = theme::CAPTURE_H - 2 * theme::SP3 - 2 * theme::BORDER;
    (h * 4 / 3, h)
}

impl App {
    fn set_thumbnail(&mut self, path: String, jpeg: &[u8]) {
        let (w, h) = thumb_box();
        let version = self.thumb.as_ref().map_or(1, |t| t.version + 1);
        if let Some((image, real)) = photos::thumbnail(jpeg, w as usize, h as usize, self.percent) {
            self.thumb = Some(Thumbnail { path, image, real, version });
        }
    }

    /// The first frame, or another interface size: the thumbnail of the last photo is made for it, and there is
    /// none when the photos are gone.
    fn set_percent(&mut self, percent: i32) {
        if self.percent != percent {
            self.percent = percent;
            self.thumb = None;
            if let Some((path, jpeg)) = photos::last().and_then(|p| photos::read(&p).map(|jpeg| (p, jpeg))) {
                self.set_thumbnail(path, &jpeg);
            }
        }
    }

    fn take_frame(&mut self) {
        match self.session.poll() {
            Some(Taken::Photo(jpeg)) => match photos::save(&jpeg) {
                Ok(path) => {
                    self.error = None;
                    self.flashed = Some(sys::now_ms());
                    self.set_thumbnail(path, &jpeg);
                }
                Err(e) => self.fail(e),
            },
            Some(Taken::Failed(why)) => self.fail(String::from(why)),
            None => {}
        }
    }

    fn fail(&mut self, why: String) {
        self.error = Some((why, sys::now_ms()));
    }

    fn toolbar(&mut self, ui: &mut Ui) {
        let session = &mut self.session;
        let mirror = &mut self.mirror;
        ui.toolbar(|ui| {
            let names: Vec<&str> = session.cameras.iter().map(|c| c.name.as_str()).collect();
            let sizes: Vec<String> = session.sizes.iter().map(|s| format!("{} x {}", s.0, s.1)).collect();
            let sizes: Vec<&str> = sizes.iter().map(String::as_str).collect();
            // nothing to choose from, nothing shown (design-system.md, "Nothing dead on screen")
            if !names.is_empty() {
                let mut chosen = session.selected;
                if ui.dropdown_w(&names, &mut chosen, dropdown_w(&names)) {
                    session.selected = chosen;
                    session.choose();
                }
            }
            if !sizes.is_empty() {
                let mut size = session.size;
                if ui.dropdown_w(&sizes, &mut size, dropdown_w(&sizes)) {
                    session.size = size;
                    session.start();
                }
            }
            let w = ui.button_width("Mirror");
            ui.push_right(w);
            let live = session.state == State::Live;
            if ui.button_w("Mirror", w, *mirror && live, live) {
                *mirror = !*mirror;
            }
        });
    }

    /// The middle of the window: the picture, scaled to fit and never stretched, or one line saying why not.
    fn preview(&self, ui: &mut Ui, area: Rect) {
        let picture = &self.session.picture;
        let flash = self.flashed.is_some_and(|t| sys::now_ms().wrapping_sub(t) < FLASH_MS);
        let empty = match &self.session.state {
            State::NoCamera => Some(("camoff", String::from("No camera"))),
            State::InUse(id) => Some(("camera", format!("In use by {}", shown_name(id)))),
            State::Off => Some(("camoff", String::from("Camera access is off"))),
            State::Stopped | State::Live => None,
        };
        let surf = ui.canvas();
        if let Some((icon, text)) = empty {
            // the icon over its line, the two centred together
            let y = area.y + (area.h - STATE_ICON - theme::SP4 - font_height(Font::Body)) / 2;
            surf.icon28(icon, area.x + (area.w - STATE_ICON) / 2, y, theme::text2());
            let x = area.x + (area.w - text_width(Font::Body, &text)) / 2;
            surf.text(Font::Body, x, y + STATE_ICON + theme::SP4, &text, theme::text2());
            return;
        }
        let (iw, ih) = (picture.width as i32, picture.height as i32);
        if iw == 0 || area.w <= 0 || area.h <= 0 {
            return;
        }
        // fitted in real pixels, so that each one is taken from the camera's picture itself
        let real = realpx::area(area, surf.percent());
        let (mut w, mut h) = (real.w, real.w * ih / iw);
        if h > real.h {
            (w, h) = (real.h * iw / ih, real.h);
        }
        let mirror = self.mirror;
        let version = picture.version.wrapping_mul(4) | u32::from(mirror) << 1 | u32::from(flash);
        realpx::paint(surf, area, theme::picture_bg(), version, |s, (left, top)| {
            let (x, y) = (left + (real.w - w) / 2, top + (real.h - h) / 2);
            s.fill(left, top, real.w, y - top, theme::picture_bg());
            s.fill(left, y + h, real.w, top + real.h - y - h, theme::picture_bg());
            s.fill(left, y, x - left, h, theme::picture_bg());
            s.fill(x + w, y, left + real.w - x - w, h, theme::picture_bg());
            if flash {
                s.fill(x, y, w, h, theme::flash());
                return;
            }
            s.paint(x, y, w, h, version, |row, from, out| {
                let start = (row * ih / h) as usize * picture.width;
                let line = &picture.pixels[start..start + picture.width];
                for (i, px) in out.iter_mut().enumerate() {
                    let sx = ((from + i as i32) * iw / w) as usize;
                    *px = line[if mirror { picture.width - 1 - sx } else { sx }];
                }
            });
        });
    }

    fn strip(&mut self, ui: &mut Ui, at: Rect) {
        ui.canvas().fill(at.x, at.y, at.w, theme::BORDER, theme::line());
        let (x, y, h) = (at.x, at.y + theme::BORDER, at.h - theme::BORDER);
        if let Some(t) = &self.thumb {
            let (w, th) = (t.image.width() as i32, t.image.height() as i32);
            let ty = y + (h - th - 2 * theme::BORDER) / 2;
            let x = x + theme::TOOLBAR_PAD_X;
            let clicked = ui.picture_button(x, ty, w, th, t.image.pixels(), t.version);
            if let Some(image) = &t.real {
                // The button stretches its picture: the sharp one goes over it, and leaves out the rim that the
                // focus ring is drawn on while a control has the keyboard.
                let rim = if ui.has_focus() { RING_RIM } else { 0 };
                let place = Rect { x: x + theme::BORDER, y: ty + theme::BORDER, w, h: th };
                let inner = Rect { x: place.x + rim, y: place.y + rim, w: w - 2 * rim, h: th - 2 * rim };
                sharp(ui.canvas(), image, place, inner, t.version);
            }
            if clicked && !sys::launch_args("photos", &[&t.path]).is_ok() {
                self.fail(String::from("Cannot open Photos"));
            }
        }
        let d = theme::SHUTTER;
        let button = Rect { x: x + (at.w - d) / 2, y: y + (h - d) / 2, w: d, h: d };
        if ui.shutter(button, self.session.can_shoot()) {
            self.session.shoot();
        }
    }

    fn status(&self, ui: &mut Ui) {
        let mode = self.session.running().map(|m| format!("{} fps", m.fps)).unwrap_or_default();
        match &self.error {
            Some((e, _)) => ui.status_bar_parts(e, photos::FOLDER, true),
            None => ui.status_bar_parts(&mode, photos::FOLDER, false),
        }
    }

    fn frame(&mut self, ui: &mut Ui) {
        ui.min_size(MIN_WIDTH, MIN_HEIGHT);
        ui.edge_to_edge();
        ui.reserve_bottom(theme::STATUS_BAR_H);

        self.set_percent(ui.canvas().percent());
        self.session.scan();
        if ui.minimized() {
            self.session.pause();
        } else {
            self.session.resume();
        }
        self.take_frame();
        if self.error.as_ref().is_some_and(|e| sys::now_ms().wrapping_sub(e.1) >= ERROR_MS) {
            self.error = None;
        }

        // Space and Enter take a photo while no control has the keyboard
        let enter = ui.key_pressed().is_some_and(|k| k.code == key::ENTER && k.mods == 0);
        if !ui.has_focus() && !ui.modal_open() && (enter || ui.char_typed() == Some(' ')) {
            self.session.shoot();
        }

        self.toolbar(ui);
        let strip = theme::CAPTURE_H + theme::BORDER;
        let (w, h) = (ui.width_available(), ui.height_available());
        let area = ui.place(w, (h - strip).max(0));
        self.preview(ui, area);
        let at = ui.place(w, strip);
        self.strip(ui, at);
        self.status(ui);

        let flashing = self.flashed.is_some_and(|t| sys::now_ms().wrapping_sub(t) < FLASH_MS);
        let streaming = self.session.running().is_some() && !ui.minimized();
        ui.request_frame_in(if streaming || flashing { FRAME_MS } else { IDLE_MS });
    }
}

/// The width a dropdown needs for its longest option.
fn dropdown_w(options: &[&str]) -> i32 {
    let longest = options.iter().map(|o| text_width(Font::Small, o)).max().unwrap_or(0);
    longest + ICON12 + 3 * theme::CELL_PAD + 2 * theme::BORDER
}

/// The name an app is shown under; an installed app's id with a capital.
fn shown_name(id: &str) -> String {
    if id == "camera" {
        return String::from("Camera");
    }
    if let Some(name) = app_names::system_name(id) {
        return String::from(name);
    }
    let mut chars = id.chars();
    match chars.next() {
        Some(first) => first.to_uppercase().chain(chars).collect(),
        None => String::from("another app"),
    }
}

/// Opened while its window is already there (typed in a terminal; the menus do this themselves): hand the
/// launch to that instance, never a second window. `--raise` marks the hand-over, so it cannot repeat.
pub fn hand_over() -> bool {
    let open = windows::list().is_some_and(|l| l.iter().any(|w| w.app_id == "camera"));
    open && sys::launch_args("camera", &["--raise"]).is_ok()
}

pub fn run() {
    let mut app = App { session: Session::new(), mirror: false, thumb: None, percent: 0, error: None, flashed: None };
    ui::run("Camera", WIDTH, HEIGHT, |ui| app.frame(ui));
}
