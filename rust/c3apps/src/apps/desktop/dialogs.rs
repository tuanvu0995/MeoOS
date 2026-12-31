//! The desktop's questions, each in a small window of its own (the design's boards: a bold question, one dim
//! line, the buttons at the lower right).

use super::{actions, new_shortcut, Desk};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::gfx::{text_width, Font};
use meokit::theme_tokens::{DS_BORDER, DS_TITLE_H};
use meokit::ui::{fit_text, key, theme, Ui};
use meokit::win;

pub enum Ask {
    /// Delete these names of the desktop folder for good?
    Delete(Vec<String>),
    /// Something could not be done.
    Notice(String),
    /// The shortcut `name` was opened and what it names is gone: remove it?
    Broken { name: String, original: String },
    /// What should a new shortcut open?
    NewShortcut,
}

const W: i32 = 360;
/// Content height: with the title bar and its border the window is 120 high, as drawn.
const H: i32 = 94;
const PAD: i32 = 8;
/// Right of the last button, as drawn.
const RIGHT: i32 = PAD + 4;
const BUTTON_H: i32 = 20;

/// Where a window with this client size stands in the middle of the desktop (`area`, the screen below the top
/// bar).
pub fn centred(area: (i32, i32), w: i32, h: i32) -> (i32, i32) {
    let (screen_w, screen_h) = win::screen_size();
    let frame = h + DS_TITLE_H + 2 * DS_BORDER;
    ((screen_w - w) / 2, screen_h - area.1 + (area.1 - frame) / 2)
}

/// How the last button of a question looks: the one that does what was asked about.
#[derive(Clone, Copy, PartialEq)]
enum Last {
    Plain,
    Primary,
    Danger,
}

/// Show the window in the middle of the desktop (`area`, the screen below the top bar) and wait for the answer.
/// The first button is the safe one and has the focus. The window has no icon in the top bar, like the desktop.
fn question(ui: &mut Ui, area: (i32, i32), title: &str, line: &str, buttons: &[&str], last: Last) -> usize {
    let mut answer = 0;
    let mut first = true;
    let opts = win::Opts { title: "Desktop", pos: Some(centred(area, W, H)), size: (W, H), flags: win::NO_CHIP };
    ui.run_over_with(&opts, |ui| {
        ui.edge_to_edge();
        let room = ui.width_available() - 2 * PAD;
        ui.canvas().text(Font::Bold, PAD, 8, &fit_text(Font::Bold, title, room), theme::fg());
        ui.canvas().text(Font::Body, PAD, 32, &fit_text(Font::Body, line, room), theme::text2());
        let total: i32 = buttons.iter().map(|b| text_width(Font::Small, b) + 26).sum::<i32>() - PAD;
        ui.spacer(ui.height_available() - PAD - BUTTON_H);
        let mut pressed = None;
        ui.row_h(BUTTON_H, |ui| {
            ui.spacer(ui.width_available() - RIGHT - total);
            for (i, b) in buttons.iter().enumerate() {
                if core::mem::take(&mut first) {
                    ui.focus_next();
                }
                let hit = match last {
                    Last::Primary if i + 1 == buttons.len() => ui.primary_button(b),
                    Last::Danger if i + 1 == buttons.len() => ui.danger_button(b),
                    _ => ui.button(b),
                };
                if hit {
                    pressed = Some(i);
                }
            }
        });
        if matches!(ui.key_pressed(), Some(k) if k.code == key::ESC) {
            pressed = Some(0);
        }
        if let Some(i) = pressed {
            answer = i;
            ui.close();
        }
    });
    answer
}

pub fn run(d: &mut Desk, ui: &mut Ui, ask: Ask) {
    match ask {
        Ask::Delete(names) => {
            let title = match names.as_slice() {
                [one] => format!("Delete \"{}\" for good?", one),
                _ => format!("Delete {} items for good?", names.len()),
            };
            if question(ui, d.screen, &title, "This cannot be undone.", &["Cancel", "Delete"], Last::Danger) == 1 {
                actions::delete(d, &names);
            }
        }
        Ask::Notice(what) => {
            question(ui, d.screen, "That did not work", &what, &["OK"], Last::Plain);
        }
        Ask::Broken { name, original } => {
            let line = format!("Its original \"{}\" is gone.", original);
            if question(ui, d.screen, "Move this shortcut to Trash?", &line, &["Cancel", "Move to Trash"], Last::Primary) == 1 {
                actions::trash_named(d, &name);
            }
        }
        Ask::NewShortcut => new_shortcut::run(d, ui),
    }
    ui.request_frame();
}
