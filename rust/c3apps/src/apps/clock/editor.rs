//! "New alarm" / "Edit alarm": a window of its own over the main one.

use super::state::App;
use super::widgets;
use crate::clock::alarms::{self, AlarmItem, DAY_LETTERS, DAY_ORDER, SNOOZE_CHOICES};
use alloc::format;
use alloc::string::String;
use meokit::gfx::{text_width, Font};
use meokit::ui::{key, segmented_width, theme, Rect, Ui};

const WIDTH: i32 = 320;
const HEIGHT: i32 = 141;
const SNOOZE_LABELS: [&str; 3] = ["5m", "10m", "15m"];
/// The snooze choice of a new alarm: 10 minutes.
const SNOOZE_DEFAULT: usize = 1;
/// The width of the hour and minute fields and of the label field.
const NUMBER_W: i32 = 40;
const LABEL_W: i32 = 184;
/// A day of the "Repeat" row, and the space between two.
const DAY_W: i32 = 22;
const DAY_GAP: i32 = theme::SP1;

/// What the window holds.
struct Edit {
    hour: String,
    minute: String,
    label: String,
    /// Monday first, as the toggles are shown.
    days: [bool; 7],
    snooze: usize,
    bad_time: bool,
    focused: bool,
}

impl Edit {
    fn of(a: Option<&AlarmItem>) -> Edit {
        let mask = a.map_or(0, |a| a.weekdays);
        Edit {
            hour: a.map_or("07".into(), |a| format!("{:02}", a.hour)),
            minute: a.map_or("00".into(), |a| format!("{:02}", a.minute)),
            label: a.map_or(String::new(), |a| a.label.clone()),
            days: DAY_ORDER.map(|bit| mask & (1 << bit) != 0),
            snooze: a
                .and_then(|a| SNOOZE_CHOICES.iter().position(|s| *s == a.snooze_min))
                .unwrap_or(SNOOZE_DEFAULT),
            bad_time: false,
            focused: false,
        }
    }

    fn weekdays(&self) -> u8 {
        (0..7)
            .filter(|i| self.days[*i])
            .fold(0, |mask, i| mask | 1 << DAY_ORDER[i])
    }
}

/// Edit alarm `index` of the list, or a new one. Returns when the window is closed; "Save" puts the alarm in
/// the list and switches it on.
pub fn run(ui: &mut Ui, app: &mut App, index: Option<usize>) {
    let old = index.and_then(|i| app.data.alarms.get(i));
    let Some(id) = old.map(|a| a.id).or_else(|| alarms::free_id(&app.data.alarms)) else {
        return;
    };
    let mut edit = Edit::of(old);
    let mut saved = None;
    ui.run_over(
        if old.is_some() { "Edit alarm" } else { "New alarm" },
        WIDTH,
        HEIGHT,
        |ui| {
            if fields(ui, &mut edit) {
                match alarms::parse_time(&edit.hour, &edit.minute) {
                    Some(time) => {
                        saved = Some(time);
                        ui.close();
                    }
                    None => {
                        edit.bad_time = true;
                        ui.request_frame();
                    }
                }
            }
        },
    );
    ui.request_frame();
    let Some((hour, minute)) = saved else { return };
    let mut item = AlarmItem {
        id,
        hour,
        minute,
        weekdays: edit.weekdays(),
        snooze_min: SNOOZE_CHOICES[edit.snooze.min(SNOOZE_CHOICES.len() - 1)],
        enabled: false,
        once_at: 0,
        label: alarms::clean_label(&edit.label),
    };
    item.arm(app.local_now());
    app.data.alarms.retain(|a| a.id != id);
    app.data.alarms.push(item);
    app.data.alarms.sort_by_key(|a| (a.hour, a.minute, a.id));
    app.alarms.selected = app.data.alarms.iter().position(|a| a.id == id);
    if let Some(i) = app.alarms.selected {
        app.apply_alarm(i);
    }
}

/// The rows of the window. True when the alarm is to be saved.
fn fields(ui: &mut Ui, edit: &mut Edit) -> bool {
    ui.edge_to_edge();
    ui.spacer(theme::SP4);
    let mut save = false;

    row(
        ui,
        "Time",
        2 * NUMBER_W + text_width(Font::Body, ":") + 2 * theme::ROW_GAP,
        |ui| {
            if !edit.focused {
                edit.focused = true;
                ui.autofocus();
            }
            save |= ui.text_input_w(&mut edit.hour, NUMBER_W).1;
            ui.label(":");
            save |= ui.text_input_w(&mut edit.minute, NUMBER_W).1;
        },
    );
    row(ui, "Label", LABEL_W, |ui| {
        save |= ui.text_input_w(&mut edit.label, LABEL_W).1;
    });
    days(ui, &mut edit.days);
    row(ui, "Snooze", segmented_width(&SNOOZE_LABELS), |ui| {
        ui.segmented(&SNOOZE_LABELS, &mut edit.snooze);
    });

    ui.spacer(theme::SP4);
    let buttons_w = ui.button_width("Cancel") + theme::ROW_GAP + ui.button_width("Save");
    let width = ui.width_available();
    let line = ui.place(width, theme::CTRL_H);
    if edit.bad_time {
        widgets::cell(
            ui,
            line,
            theme::SP4,
            Font::Small,
            "Time: 00:00 to 23:59",
            theme::text_red(),
        );
    }
    let mut cancel = false;
    ui.region(
        Rect {
            x: line.x + line.w - theme::SP4 - buttons_w,
            w: buttons_w,
            ..line
        },
        |ui| {
            ui.row(|ui| {
                cancel = ui.button("Cancel");
                save |= ui.primary_button("Save");
            });
        },
    );
    if cancel || matches!(ui.key_pressed(), Some(k) if k.plain() && k.code == key::ESC) {
        ui.close();
        return false;
    }
    save
}

/// "Repeat": seven cells that end at the right edge, the chosen days filled.
fn days(ui: &mut Ui, chosen: &mut [bool; 7]) {
    let width = ui.width_available();
    let r = ui.place(width, theme::ROW_H);
    widgets::cell(ui, r, theme::SP4, Font::Body, "Repeat", theme::fg());
    let left = r.x + r.w - theme::SP4 - (7 * (DAY_W + DAY_GAP) - DAY_GAP);
    let y = r.y + (r.h - theme::CTRL_H) / 2;
    for (i, letter) in DAY_LETTERS.iter().enumerate() {
        let cell = Rect {
            x: left + i as i32 * (DAY_W + DAY_GAP),
            y,
            w: DAY_W,
            h: theme::CTRL_H,
        };
        let on = chosen[i];
        ui.region(cell, |ui| {
            if ui.button_w(letter, DAY_W, on, true) {
                chosen[i] = !on;
                ui.request_frame();
            }
        });
    }
}

/// A label at the left and, against the right edge, the `w` pixels of controls that `f` creates.
fn row(ui: &mut Ui, label: &str, w: i32, f: impl FnOnce(&mut Ui)) {
    let width = ui.width_available();
    let r = ui.place(width, theme::ROW_H);
    widgets::cell(ui, r, theme::SP4, Font::Body, label, theme::fg());
    let y = r.y + (r.h - theme::CTRL_H) / 2;
    ui.region(
        Rect {
            x: r.x + r.w - theme::SP4 - w,
            y,
            w,
            h: theme::CTRL_H,
        },
        |ui| ui.row(f),
    );
}
