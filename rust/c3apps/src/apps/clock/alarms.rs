//! The Alarms tab: the list with a switch in every row, and what can be done with an alarm.

use super::editor;
use super::state::{App, SYNC_SHOWN_MS};
use super::widgets::{self, BAR_H, STATUS_H};
use crate::alarm;
use crate::clock::alarms::{self, MAX_ALARMS};
use crate::clock::timefmt;
use alloc::format;
use meokit::gfx::Font;
use meokit::notify;
use meokit::ui::{key, theme, Rect, Ui};

/// Where the label and the repeat text start: the label from the left, the repeat text from the right.
const LABEL_X: i32 = 64;
const REPEAT_START: i32 = 126;
/// The end of a row that belongs to the switch.
const SWITCH_END: i32 = theme::SWITCH_W + 2 * theme::SP4;

#[derive(Default)]
pub struct AlarmsUi {
    pub selected: Option<usize>,
}

#[derive(Clone, Copy)]
enum Action {
    Add,
    Edit(usize),
    Remove(usize),
}

pub fn draw(ui: &mut Ui, app: &mut App) {
    // the next alarm and the wait for it change on their own, and so does the system's table
    ui.request_frame_in(SYNC_SHOWN_MS);
    ui.spacer(theme::SP2);
    if notify::is_self_muted() {
        widgets::centred(ui, Font::Small, "Notifications are off", theme::text_red());
    }
    let count = app.data.alarms.len();
    if app.alarms.selected.is_some_and(|i| i >= count) {
        app.alarms.selected = None;
    }
    let bar_top = ui.h - STATUS_H - BAR_H;
    let list_h = bar_top - widgets::y(ui);
    let mut action = None;
    let mut switched = None;
    let (list, selected) = (&app.data.alarms, &mut app.alarms.selected);
    ui.scroll_area(list_h, |ui| {
        if list.is_empty() {
            ui.empty_state("No alarms");
        }
        for (i, a) in list.iter().enumerate() {
            let chosen = *selected == Some(i);
            let (row, area) = widgets::list_row(ui, chosen, SWITCH_END);
            if area.clicked {
                *selected = Some(i);
                if area.double {
                    action = Some(Action::Edit(i));
                }
            }
            let ink = match (chosen, a.enabled) {
                (true, _) => theme::on_accent(),
                (false, true) => theme::fg(),
                (false, false) => theme::text2(),
            };
            let dim = if chosen { theme::on_accent() } else { theme::text2() };
            widgets::cell(ui, row, theme::SP4, Font::Bold, &timefmt::hm(a.hour, a.minute), ink);
            let room = row.w - LABEL_X - REPEAT_START - theme::SP4;
            widgets::cell(
                ui,
                row,
                LABEL_X,
                Font::Body,
                &meokit::ui::fit_text(Font::Body, &a.label, room),
                ink,
            );
            widgets::cell(
                ui,
                row,
                row.w - REPEAT_START,
                Font::Small,
                &alarms::repeat_text(a.weekdays),
                dim,
            );
            let switch = Rect {
                x: row.x + row.w - theme::SP4 - theme::SWITCH_W,
                w: theme::SWITCH_W,
                ..row
            };
            let mut on = a.enabled;
            ui.region(switch, |ui| {
                if ui.toggle("", &mut on) {
                    switched = Some(i);
                }
            });
        }
    });

    let selected = app.alarms.selected;
    let can_add = alarms::free_id(&app.data.alarms).is_some();
    match ui.key_pressed().filter(|k| k.plain()).map(|k| k.code) {
        Some(key::UP) if count > 0 => app.alarms.selected = Some(selected.map_or(0, |i| i.saturating_sub(1))),
        Some(key::DOWN) if count > 0 => app.alarms.selected = Some(selected.map_or(0, |i| (i + 1).min(count - 1))),
        Some(key::DELETE) => action = selected.map(Action::Remove),
        _ => {}
    }
    widgets::button_bar(ui, bar_top, |ui| {
        if ui.button_enabled("Add", can_add) {
            action = Some(Action::Add);
        }
        if ui.button_enabled("Edit", selected.is_some()) {
            action = selected.map(Action::Edit);
        }
        if ui.button_enabled("Remove", selected.is_some()) {
            action = selected.map(Action::Remove);
        }
    });
    status(ui, app);

    if let Some(i) = switched {
        let local = app.local_now();
        if let Some(a) = app.data.alarms.get_mut(i) {
            if a.enabled {
                a.enabled = false;
            } else {
                a.arm(local);
            }
        }
        app.apply_alarm(i);
        ui.request_frame();
    }
    match action {
        Some(Action::Add) => editor::run(ui, app, None),
        Some(Action::Edit(i)) => editor::run(ui, app, Some(i)),
        Some(Action::Remove(i)) => {
            remove(app, i);
            ui.request_frame();
        }
        None => {}
    }
}

/// "Next 14:30" and how long until then.
fn status(ui: &mut Ui, app: &App) {
    let Some(local) = app.local_now() else {
        return ui.status_bar("Time not set");
    };
    let snooze_end = app.snooze_end.map(|utc| utc as i64 + app.offset as i64);
    match alarms::next_ring(&app.data.alarms, local, snooze_end) {
        Some(when) => {
            let c = timefmt::civil(when);
            // whole minutes, rounded up, so that "in 1m" turns into the alarm and not into "in 0m"
            let wait = ((when - local) as u64 + 59) / 60 * 60;
            ui.status_bar_parts(
                &format!("Next {}", timefmt::hm(c.hour, c.minute)),
                &format!("in {}", timefmt::span(wait)),
                false,
            );
        }
        None => ui.status_bar(&format!("{} of {} alarms", app.data.alarms.len(), MAX_ALARMS)),
    }
}

/// Take alarm `index` out of the list and of the system's table.
fn remove(app: &mut App, index: usize) {
    if index >= app.data.alarms.len() {
        return;
    }
    let key = app.data.alarms.remove(index).key();
    app.alarms.selected = None;
    let _ = alarm::cancel(&key);
    app.save();
    app.sync_alarms();
}
