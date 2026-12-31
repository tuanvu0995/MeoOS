//! The countdown: one large digit in the middle of the screen. Its window is closed before the picture is
//! taken, so it is never in it. Esc cancels.

use super::{common, pixel, Step, Window, EV_SCALE};
use alloc::format;
use alloc::vec::Vec;
use meokit::gfx::{font_height, text_width, Font, Surface};
use meokit::{sys, theme, win};

const SIDE: i32 = 48;

fn digit(s: &mut Surface, seconds: u32) {
    s.fill(0, 0, SIDE, SIDE, pixel(theme::menu_bg()));
    let text = format!("{seconds}");
    let x = (SIDE - text_width(Font::Large, &text)) / 2;
    let y = (SIDE - font_height(Font::Large)) / 2;
    s.text(Font::Large, x, y, &text, pixel(theme::accent_line()));
}

/// Count down `seconds`. None when it ran out; else the step that replaces the capture.
pub fn run(seconds: u32) -> Option<Step> {
    let open = || {
        let (sw, sh) = win::screen_size();
        Window::open((sw - SIDE) / 2, (sh - SIDE) / 2, SIDE, SIDE, win::NO_CHIP | win::FLOATING)
    };
    let Some(mut window) = open() else { return Some(Step::Quit) };
    let mut back = Vec::new();
    let start = sys::now_ms();
    let total = seconds * 1000;
    loop {
        let gone = sys::now_ms().wrapping_sub(start);
        if gone >= total {
            return None;
        }
        let left = total - gone;
        window.draw(&mut back, |s| digit(s, left.div_ceil(1000)));
        // until the digit changes, or an event
        match win::wait(window.0, (left - 1) % 1000 + 1) {
            Ok(Some(ev)) if ev.kind == win::EV_KEY && ev.down != 0 && ev.key == win::KEY_ESC => return Some(Step::Quit),
            // another interface size: the middle is elsewhere, and so small a window keeps its old pixels
            Ok(Some(ev)) if ev.kind == EV_SCALE => match open() {
                Some(w) => window = w,
                None => return Some(Step::Quit),
            },
            Ok(Some(ev)) => {
                if let Some(step) = common(&ev) {
                    return Some(step);
                }
            }
            Ok(None) => {}
            Err(()) => return Some(Step::Quit),
        }
    }
}
