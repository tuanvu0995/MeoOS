//! The permission prompt. A system app the kernel starts when a sandboxed app uses a permission the user has
//! not decided on: it shows the question in a window of its own and hands the answer to the kernel, which
//! stores it and lets the waiting app continue. The app cannot draw into this window or click in it.
use crate::pkg;
use meokit::appicon;
use meokit::gfx::{font_height, text_width, Font};
use meokit::sandbox::{self, Permission, Prompt};
use meokit::sys;
use meokit::ui::{self, theme};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The kernel gives up after two minutes; close a little earlier so no stale question stays on screen.
const GIVE_UP_MS: u32 = 110_000;
/// The buttons do nothing for the first moment, so a prompt that appears under the user's clicking or typing
/// is not answered by accident.
const ARM_MS: u32 = 500;

// The layout of the design: window 360 wide, 8 px padding, a 64 px icon, 12 px gap, the question wrapped at 33
// characters, one 24 px row with the app id, the buttons at the bottom right.
const WIDTH: i32 = 360;
const PAD: i32 = 8;
const ICON: i32 = 64;
const ICON_GAP: i32 = 12;
const WRAP: usize = 33;
const LINE_H: i32 = 20;
const ID_ROW_H: i32 = 24;
const NAME_MAX: usize = 32;
/// Height of the whole window in the design for a question of up to two lines, and what of it is not content:
/// 1 px border, the 24 px title bar and its 1 px line. `ui::run` takes the height of the content.
const HEIGHT_TWO_LINES: i32 = 152;
const CHROME_H: i32 = 1 + 24 + 1;

/// The app's name as shown: at most NAME_MAX characters, cut with "..." between characters, never inside one.
fn short_name(name: &str) -> String {
    if name.chars().count() <= NAME_MAX {
        return String::from(name);
    }
    let mut s: String = name.chars().take(NAME_MAX - 3).collect();
    s.push_str("...");
    s
}

/// Break text into lines of at most `max` characters, at spaces; a word longer than a line is split.
fn wrap(text: &str, max: usize) -> Vec<String> {
    let mut lines: Vec<String> = Vec::new();
    let mut line = String::new();
    let mut len = 0;
    for word in text.split(' ') {
        let mut w: Vec<char> = word.chars().collect();
        loop {
            let need = w.len() + if len > 0 { 1 } else { 0 };
            if len + need <= max {
                if len > 0 {
                    line.push(' ');
                }
                line.extend(w.iter());
                len += need;
                break;
            }
            if len > 0 {
                lines.push(core::mem::take(&mut line));
                len = 0;
                continue;
            }
            // the word alone is longer than a line
            line.extend(w.drain(..max));
            lines.push(core::mem::take(&mut line));
        }
    }
    if len > 0 {
        lines.push(line);
    }
    lines
}

fn ask(q: &Prompt) -> Option<bool> {
    let mut answer = None;
    let start = sys::now_ms();
    let name = short_name(&q.app_name);
    // running generated code gets its own words, which name the risk, and Deny holds the keyboard focus
    let jit = q.permission == Permission::Jit;
    let text = if jit {
        format!("{} wants to run code it creates while running (JIT). This makes a flaw in the app easier to attack.", name)
    } else if let Some(p) = &q.port {
        format!(
            "Allow {} to accept {} connections on port {} from {}?",
            name,
            if p.udp { "UDP" } else { "TCP" },
            p.port,
            if p.any_source { "anywhere" } else { "the local network" }
        )
    } else {
        format!("Allow {} to {}?", name, q.permission.detail())
    };
    let question = wrap(&text, WRAP);
    let mut first = true;
    let lines = question.len() as i32;
    let block_h = ICON.max(lines * LINE_H + ID_ROW_H);
    let height = HEIGHT_TWO_LINES - CHROME_H + LINE_H * (lines - 2).max(0);
    // The icon the package came with, if it has a valid one: a fixed-size record the kernel read and checked,
    // which needs no decoding here. Without it the drawing routine shows the letter tile.
    let icon = pkg::icon(&q.app_id);
    ui::run("Permission", WIDTH, height, |ui| {
        // No app window may lie over the question, take the keyboard from it or click it. Without that
        // guarantee nothing is asked.
        if !ui.trust() {
            ui.close();
            return;
        }
        // The question can end without any input here (the asking app is gone, the screen was locked, nobody
        // answered in time): the toolkit runs this closure without input only when asked to.
        ui.request_frame_in(500);
        // The window's padding is the design's, not the toolkit's: everything is placed from the corner.
        ui.edge_to_edge();
        let r = ui.place(1, PAD + block_h);
        let (left, top) = (r.x + PAD, r.y + PAD);
        // the text ends where the Allow button ends, inside the frame line
        let (tx, right) = (left + ICON + ICON_GAP, ui.w - PAD);
        let s = ui.canvas();
        appicon::draw(s, left, top, ICON, icon.as_deref(), &q.app_id, &q.app_name);
        for (i, line) in question.iter().enumerate() {
            s.text(Font::Bold, tx, top + i as i32 * LINE_H + (LINE_H - font_height(Font::Bold)) / 2, line, theme::fg());
        }
        // The id is set by the system and cannot be chosen by the app, unlike its name: always shown, never cut.
        let idy = top + lines * LINE_H;
        let idf = if q.app_id.chars().count() > 28 { Font::Small } else { Font::Body };
        s.text(Font::Body, tx, idy + (ID_ROW_H - font_height(Font::Body)) / 2, "ID", theme::fg());
        s.text(idf, right - text_width(idf, &q.app_id), idy + (ID_ROW_H - font_height(idf)) / 2, &q.app_id, theme::text2());
        // Deny, then Allow, both plain: neither is the default, and no key answers unless the user moves the
        // keyboard focus to a button with Tab first.
        // at the bottom right, the padding away from both edges
        ui.spacer(ui.height_available() - theme::CTRL_H - PAD);
        ui.row(|ui| {
            let button = |label| text_width(Font::Small, label) + 2 * (theme::BTN_PAD + theme::BORDER);
            ui.push_right(button("Deny") + theme::ROW_GAP + button("Allow") + PAD);
            let armed = sys::now_ms().wrapping_sub(start) > ARM_MS;
            if jit && core::mem::take(&mut first) {
                ui.focus_next();
            }
            if ui.button("Deny") && armed {
                answer = Some(false);
            }
            if ui.button("Allow") && armed {
                answer = Some(true);
            }
        });
        if answer.is_some() || sys::now_ms().wrapping_sub(start) > GIVE_UP_MS || !sandbox::prompt_pending(q.serial) {
            ui.close();
        }
    });
    answer
}

pub fn main(_args: Vec<String>) {
    // The kernel starts this program when an app has a question. It stays for the questions that follow and
    // ends after a few idle seconds, so no process is kept around while nobody asks.
    let mut idle = 0;
    while idle < 3 {
        match sandbox::prompt_wait(1000) {
            Some(q) => {
                let answer = ask(&q);
                sandbox::prompt_answer(q.serial, answer);
                idle = 0;
            }
            None => idle += 1,
        }
    }
}
