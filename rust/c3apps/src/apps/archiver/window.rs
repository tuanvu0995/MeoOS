//! The two small windows of the Archiver: a job in progress, and a message. Both have the layout of the design's
//! dialog: a bold line, a dim line, and buttons at the bottom right.

use super::job::{Job, Report};
use meokit::gfx::{text_width, Font};
use meokit::ui::{self, key, theme, Ui};

const WIDTH: i32 = 296;
/// Window heights without the title bar.
const PROGRESS_H: i32 = 106;
const MESSAGE_H: i32 = 88;
/// The text lines and the progress bar, from the top of the window.
const TITLE_Y: i32 = 8;
const LINE_Y: i32 = 32;
const BAR_Y: i32 = 60;
/// A slice of work between two looks at the input.
const SLICE_MS: u32 = 40;

/// Opens a window, over `over` when the question belongs to a window that is open.
fn show(over: Option<&mut Ui>, height: i32, frame: impl FnMut(&mut Ui)) {
    match over {
        Some(ui) => ui.run_over("Archiver", WIDTH, height, frame),
        None => drop(ui::run("Archiver", WIDTH, height, frame)),
    }
}

fn lines(ui: &mut Ui, title: &str, line: &str) {
    ui.menubar("Archiver", &[]);
    let room = ui.w - 2 * theme::PAD_X;
    let title = ui::fit_text(Font::Bold, title, room);
    ui.canvas().text(Font::Bold, theme::PAD_X, TITLE_Y, &title, theme::fg());
    let line = ui::fit_text(Font::Body, line, room);
    ui.canvas().text(Font::Body, theme::PAD_X, LINE_Y, &line, theme::text2());
}

/// Moves the layout to `y`, a row from the top of a window with margins.
fn skip_to(ui: &mut Ui, y: i32) {
    let now = ui.h - theme::PAD_Y - ui.height_available();
    ui.spacer(y - now);
}

/// The one button, at the bottom right. True when pressed.
fn button(ui: &mut Ui, label: &str, primary: bool) -> bool {
    skip_to(ui, ui.h - theme::PAD_X - theme::CTRL_H);
    let width = text_width(Font::Small, label) + 2 * (theme::BTN_PAD + theme::BORDER);
    let mut pressed = false;
    ui.row(|ui| {
        ui.push_right(width);
        pressed = if primary { ui.primary_button(label) } else { ui.button(label) };
    });
    pressed
}

/// Shows the progress of `job` until it is over; returns the message it ends with. Cancel, Esc and closing the
/// window stop the job and remove what it had written.
pub fn progress(over: Option<&mut Ui>, job: &mut Job) -> Option<Report> {
    let mut end = None;
    // stays set: a frame may run twice for one event
    let mut cancelled = false;
    show(over, PROGRESS_H, |ui| {
        ui.intercept_close(true);
        lines(ui, &job.title, &job.count());
        skip_to(ui, BAR_Y);
        ui.progress(job.percent());
        let pressed = button(ui, "Cancel", false);
        cancelled |= pressed || ui.close_requested() || ui.key_pressed().is_some_and(|k| k.code == key::ESC);
        // The input is read before the next slice of work: a slice may finish the job, which cannot be undone.
        if !cancelled && end.is_none() {
            end = job.run(SLICE_MS);
        }
        if cancelled || end.is_some() {
            ui.close();
        } else {
            ui.request_frame();
        }
    });
    end.unwrap_or_else(|| {
        job.cancel();
        None
    })
}

/// Shows `report` until OK.
pub fn message(over: Option<&mut Ui>, report: &Report) {
    show(over, MESSAGE_H, |ui| {
        lines(ui, &report.title, &report.message);
        let done = ui.key_pressed().is_some_and(|k| k.code == key::ENTER || k.code == key::ESC);
        if button(ui, "OK", true) || done {
            ui.close();
        }
    });
}
