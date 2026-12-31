//! After saving: a small picture at the bottom right for five seconds. A click on it shows a picture's folder in
//! Files and plays a recording (its first frame is on the card) in Video; the button moves the file to the Trash. It does not take the keyboard.

use super::{common, failed, pixel, Step, Window, EV_SCALE};
use alloc::vec::Vec;
use c3apps::realpx::px;
use c3pixel::{scale, Frame};
use meokit::capture::Picture;
use meokit::gfx::{font_height, Font, Surface};
use meokit::{fs, sys, theme, win};

const W: i32 = 160;
const IMAGE_H: i32 = 96;
const ROW_H: i32 = 24;
const H: i32 = IMAGE_H + ROW_H + 1;
const EDGE: i32 = 8; // from the right and bottom of the work area
const SHOWN_MS: u32 = 5000;

/// The picture made to fit into W x IMAGE_H inside the border, in the real pixels of the interface size `percent`.
fn fitted(frame: &Frame, (w, h): (usize, usize), percent: i32) -> c3pixel::Image {
    let (max_w, max_h) = (px(W - 2, percent) as usize, px(IMAGE_H - 2, percent) as usize);
    let (mut tw, mut th) = scale::fit_width(w, h, max_w);
    if th > max_h {
        (tw, th) = ((w * max_h / h).max(1), max_h);
    }
    scale::downscale(frame, tw, th)
}

fn draw(s: &mut Surface, image: &c3pixel::Image, name: &str) {
    s.fill(0, 0, W, IMAGE_H, pixel(theme::desktop()));
    let (w, h) = (image.width() as i32, image.height() as i32);
    let percent = s.percent();
    let (x, y) = ((px(W, percent) - w) / 2, (px(IMAGE_H, percent) - h) / 2);
    for row in 0..h {
        let from = &image.pixels()[(row * w) as usize..((row + 1) * w) as usize];
        s.row_mut(y + row)[x as usize..(x + w) as usize].copy_from_slice(from);
    }
    s.fill(0, IMAGE_H, W, H - IMAGE_H, pixel(theme::menu_bg()));
    s.fill(0, IMAGE_H, W, 1, pixel(theme::line()));
    let ty = IMAGE_H + 1 + (ROW_H - font_height(Font::Small)) / 2;
    s.text(Font::Small, 8, ty, name, pixel(theme::fg()));
    s.icon12("bin", W - 20, IMAGE_H + 1 + (ROW_H - 12) / 2, pixel(theme::fg()));
}

/// The part of the file name that differs from one picture to the next: the time.
fn short_name(path: &str) -> &str {
    let file = path.rsplit('/').next().unwrap_or(path);
    file.strip_prefix("Screenshot_").or_else(|| file.strip_prefix("Recording_")).and_then(|rest| rest.split_once('_')).map_or(file, |(_, time)| time)
}

pub fn run(picture: &Picture, path: &str) -> Step {
    let (w, h) = (picture.w as usize, picture.h as usize);
    let Some(frame) = Frame::new(&picture.px, w, h, w) else { return Step::Quit };
    let mut back = Vec::new();
    let mut open = || {
        let area = win::work_area();
        let flags = win::NO_CHIP | win::NO_FOCUS | win::POPUP | win::FLOATING; // square corners, on top
        let window = Window::open(area.x + area.w - W - EDGE, area.y + area.h - H - EDGE, W, H, flags)?;
        let image = fitted(&frame, (w, h), window.percent());
        window.draw(&mut back, |s| draw(s, &image, short_name(path)));
        Some(window)
    };
    let Some(mut window) = open() else { return Step::Quit };
    let start = sys::now_ms();
    loop {
        let gone = sys::now_ms().wrapping_sub(start);
        if gone >= SHOWN_MS {
            return Step::Quit;
        }
        let ev = match win::wait(window.0, SHOWN_MS - gone) {
            Ok(Some(ev)) => ev,
            Ok(None) => continue,
            Err(()) => return Step::Quit,
        };
        if let Some(step) = common(&ev) {
            return step;
        }
        // another interface size: the corner of the work area is elsewhere
        if ev.kind == EV_SCALE {
            match open() {
                Some(w) => window = w,
                None => return Step::Quit,
            }
        }
        if ev.kind == win::EV_MOUSE_DOWN && ev.button == 1 {
            if ev.y >= IMAGE_H && ev.x >= W - 24 {
                if fs::trash(path).is_err() {
                    failed("The picture could not be moved to the Trash");
                }
            } else {
                // a recording is played; a picture is shown in its folder
                let started = if path.ends_with(".webm") {
                    sys::launch_args("video", &[path])
                } else {
                    sys::launch_args("explorer", &[path.rsplit_once('/').map_or("/", |(dir, _)| dir)])
                };
                if started.is_err() {
                    failed("It could not be opened");
                }
            }
            return Step::Quit;
        }
    }
}
