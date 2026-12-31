//! The Stopwatch tab.

use super::state::App;
use super::widgets::{self, STATUS_H};
use crate::clock::stopwatch::{Lap, MAX_LAPS};
use crate::clock::timefmt;
use alloc::format;
use alloc::vec::Vec;
use meokit::gfx::Font;
use meokit::ui::{theme, Ui};

/// Where the columns of the lap table are: the tag from the left, the end of the lap time from the right.
const TAG_X: i32 = 48;
const TIME_END: i32 = 104;
/// The stopwatch shows tenths of a second while it runs.
const FRAME_MS: u32 = 100;

pub fn draw(ui: &mut Ui, app: &mut App) {
    let now = app.now;
    let running = app.data.stopwatch.running();
    let total = app.data.stopwatch.total_ms(&now);
    let laps = app.data.stopwatch.laps.len();
    if running {
        ui.request_frame_in(FRAME_MS);
    }

    ui.spacer(theme::SP5);
    widgets::centred(ui, Font::Large, &timefmt::stopwatch(total, !running), theme::fg());
    widgets::centred(ui, Font::Small, &format!("Lap {}", laps + 1), theme::text2());
    ui.spacer(theme::SP5);

    let mut changed = false;
    let buttons = [
        (if running { "Stop" } else { "Start" }, true),
        ("Lap", running && laps < MAX_LAPS),
        ("Reset", total > 0 || laps > 0),
    ];
    match widgets::centred_buttons(ui, true, &buttons) {
        Some(0) if running => {
            app.data.stopwatch.stop(&now);
            changed = true;
        }
        Some(0) => {
            app.data.stopwatch.start(&now);
            changed = true;
        }
        Some(1) => changed = app.data.stopwatch.lap(&now),
        Some(_) => {
            app.data.stopwatch.reset();
            changed = true;
        }
        None => {}
    }
    if changed {
        app.save();
        ui.request_frame();
    }
    ui.spacer(theme::SP5);
    widgets::rule(ui);

    // the lap that is being taken stands above the finished ones, without a tag
    let mut rows: Vec<Lap> = app.data.stopwatch.lap_rows();
    let total = app.data.stopwatch.total_ms(&now);
    if let Some(&last) = app.data.stopwatch.laps.last() {
        let lap = Lap {
            number: rows.len() + 1,
            time_ms: total.saturating_sub(last),
            total_ms: total,
            fastest: false,
            slowest: false,
        };
        rows.insert(0, lap);
    }
    let width = ui.width_available();
    let head = ui.place(width, theme::TABLE_ROW_H);
    widgets::cell(ui, head, theme::SP4, Font::Body, "Lap", theme::text2());
    widgets::cell_right(ui, head, TIME_END, Font::Body, "Time", theme::text2());
    widgets::cell_right(ui, head, theme::SP4, Font::Body, "Total", theme::text2());
    widgets::rule(ui);
    let list_h = ui.h - STATUS_H - widgets::y(ui);
    ui.scroll_area(list_h, |ui| {
        for lap in &rows {
            let width = ui.width_available();
            let row = ui.place(width, theme::TABLE_ROW_H);
            widgets::cell(ui, row, theme::SP4, Font::Body, &format!("{}", lap.number), theme::fg());
            if lap.fastest {
                widgets::cell_small_bold(ui, row, TAG_X, "min", theme::text_green());
            } else if lap.slowest {
                widgets::cell_small_bold(ui, row, TAG_X, "max", theme::text_red());
            }
            widgets::cell_right(ui, row, TIME_END, Font::Body, &timefmt::lap(lap.time_ms), theme::fg());
            widgets::cell_right(
                ui,
                row,
                theme::SP4,
                Font::Body,
                &timefmt::lap(lap.total_ms),
                theme::text2(),
            );
        }
    });
    let state = if app.data.stopwatch.running() {
        "Running"
    } else {
        "Stopped"
    };
    ui.status_bar_parts(state, &format!("{} laps", rows.len()), false);
}
