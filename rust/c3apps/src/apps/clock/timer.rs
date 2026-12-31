//! The Timer tab: one countdown.

use super::state::{App, TIMER_KEY};
use super::widgets;
use crate::alarm::{self, Alarm, Kind};
use crate::clock::timefmt;
use crate::clock::timer::{parse_duration, State, PRESETS};
use alloc::format;
use alloc::string::String;
use meokit::gfx::{font_height, Font};
use meokit::notify;
use meokit::sys;
use meokit::ui::{theme, Rect, Ui};

/// The width of a duration field.
const NUMBER_W: i32 = 40;
/// Space between the fields' row and the presets, so that their controls stand a row's step apart.
const PRESET_DROP: i32 = 5;
/// How often a running countdown is looked at again.
const FRAME_MS: u32 = 200;

/// The three duration fields as the user typed them.
pub struct TimerUi {
    hours: String,
    minutes: String,
    seconds: String,
}

impl TimerUi {
    pub fn new(duration_s: u32) -> TimerUi {
        TimerUi {
            hours: format!("{:02}", duration_s / 3600),
            minutes: format!("{:02}", duration_s / 60 % 60),
            seconds: format!("{:02}", duration_s % 60),
        }
    }
}

/// The timer's entry in the system's alarm table: it rings even if Clock is closed by then. It has to be a
/// `Relative` entry: the system takes the look of the notification from the kind of the entry.
fn table_entry(seconds: u32, duration_s: u32) -> Alarm {
    Alarm {
        key: TIMER_KEY.into(),
        kind: Kind::Relative {
            seconds: seconds as u64,
        },
        title: "Timer".into(),
        body: timefmt::duration(duration_s),
        alert: true,
        snooze_min: 0,
    }
}

pub fn draw(ui: &mut Ui, app: &mut App) {
    let now = app.now;
    let state = app.data.timer.state;
    let left = app.data.timer.remaining_ms(&now);
    let running = app.data.timer.running();
    if running {
        ui.request_frame_in(FRAME_MS);
    }

    ui.spacer(theme::SP5);
    widgets::centred(ui, Font::Large, &timefmt::countdown(left), theme::fg());
    let ends = app
        .local_now()
        .filter(|_| running)
        .map(|local| timefmt::civil(local + ((left + 999) / 1000) as i64));
    let ends = ends.map_or(String::new(), |c| format!("Ends {}", timefmt::hm(c.hour, c.minute)));
    widgets::centred(ui, Font::Small, &ends, theme::text2());
    ui.spacer(theme::SP4);
    let width = ui.width_available();
    let bar = ui.place(width, theme::ROW_H / 2);
    let percent = app.data.timer.percent(&now);
    ui.region(
        Rect {
            x: bar.x + theme::SP4,
            w: bar.w - 2 * theme::SP4,
            ..bar
        },
        |ui| ui.progress(percent),
    );
    ui.spacer(theme::SP4);

    let mut changed = false;
    let start = if running { "Pause" } else { "Start" };
    match widgets::centred_buttons(ui, true, &[(start, true), ("Reset", state != State::Idle)]) {
        Some(0) if running => {
            app.data.timer.pause(&now);
            let _ = alarm::cancel(TIMER_KEY);
            changed = true;
        }
        Some(0) => {
            let seconds = app.data.timer.start(&now);
            if let Err(e) = alarm::set(&table_entry(seconds, app.data.timer.duration_s)) {
                sys::print(&format!("clock: timer: {:?}\n", e));
            }
            changed = true;
        }
        Some(_) => {
            app.data.timer.reset();
            let _ = alarm::cancel(TIMER_KEY);
            changed = true;
        }
        None => {}
    }
    ui.spacer(theme::SP5);
    changed |= duration(ui, app);
    if notify::is_self_muted() {
        ui.spacer(theme::SP4);
        widgets::centred(ui, Font::Small, "Notifications are off", theme::text_red());
    }
    if changed {
        app.save();
        ui.request_frame();
    }
    let word = match app.data.timer.state {
        State::Idle => "Ready",
        State::Running { .. } => "Running",
        State::Paused { .. } => "Paused",
        State::Done => "Done",
    };
    ui.status_bar_parts(word, &timefmt::duration(app.data.timer.duration_s), false);
}

/// The "Duration" panel: the three fields and the presets. The duration can be changed only while nothing is
/// counting. True if it was.
fn duration(ui: &mut Ui, app: &mut App) -> bool {
    let editable = matches!(app.data.timer.state, State::Idle | State::Done);
    let h = Ui::group_height(2);
    let width = ui.width_available();
    let place = ui.place(width, h + font_height(Font::Small) / 2);
    let mut changed = false;
    ui.region(
        Rect {
            x: place.x + theme::SP4,
            w: place.w - 2 * theme::SP4,
            ..place
        },
        |ui| {
            ui.group("Duration", h, |ui| {
                let mut typed = false;
                let inner = ui.width_available();
                let line = ui.place(inner, theme::ROW_H);
                widgets::cell(ui, line, 0, Font::Body, "h : m : s", theme::fg());
                let w = 3 * NUMBER_W + 2 * meokit::gfx::text_width(Font::Body, ":") + 4 * theme::ROW_GAP;
                let y = line.y + (line.h - theme::CTRL_H) / 2;
                ui.region(
                    Rect {
                        x: line.x + line.w - w,
                        y,
                        w,
                        h: theme::CTRL_H,
                    },
                    |ui| {
                        ui.row(|ui| {
                            typed |= ui.text_input_w(&mut app.timer.hours, NUMBER_W).0;
                            ui.label(":");
                            typed |= ui.text_input_w(&mut app.timer.minutes, NUMBER_W).0;
                            ui.label(":");
                            typed |= ui.text_input_w(&mut app.timer.seconds, NUMBER_W).0;
                        });
                    },
                );
                if typed && !editable {
                    app.timer = TimerUi::new(app.data.timer.duration_s);
                    ui.request_frame();
                } else if typed {
                    if let Some(seconds) = parse_duration(&app.timer.hours, &app.timer.minutes, &app.timer.seconds) {
                        changed |= app.data.timer.set_duration(seconds);
                    }
                }
                ui.spacer(PRESET_DROP);
                ui.row(|ui| {
                    for (label, seconds) in PRESETS {
                        if ui.button_enabled(label, editable) && app.data.timer.set_duration(seconds) {
                            app.timer = TimerUi::new(seconds);
                            changed = true;
                        }
                    }
                });
            });
        },
    );
    changed
}
