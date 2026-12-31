//! The World tab: the local time, a list of cities, and the dialog that adds one.

use super::state::App;
use super::widgets::{self, BAR_H};
use crate::clock::search;
use crate::clock::store::{CityRef, MAX_CITIES};
use crate::clock::timefmt;
use crate::tz::Table;
use crate::zonepick;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::gfx::Font;
use meokit::ui::{key, theme, PickEvent, PickRow, PickTexts, Ui};

/// Shown instead of a time while the clock is not set.
const NO_TIME: &str = "--:--";
/// The columns of a city, as pixels from the right edge of the row: where the time, the offset and the day
/// label end or start.
const OFFSET_END: i32 = 64;
const DAY_START: i32 = 184;
/// How often the time of this tab is looked at again.
const FRAME_MS: u32 = 250;

#[derive(Default)]
pub struct WorldUi {
    selected: Option<usize>,
    /// The "Add city" dialog: what is typed and the row chosen.
    adding: Option<(String, Option<usize>)>,
}

#[derive(Clone, Copy)]
enum Action {
    Add,
    Remove,
    Up,
    Down,
}

pub fn draw(ui: &mut Ui, app: &mut App) {
    ui.request_frame_in(FRAME_MS);
    let local = app.local_now().map(timefmt::civil);
    let table = Table::new(&app.table);

    ui.spacer(theme::SP5);
    let time = local.map_or("--:--:--".into(), |c| timefmt::hms(&c));
    widgets::centred(ui, Font::Large, &time, theme::fg());
    let date = match local {
        Some(c) => format!("{}, {}", timefmt::date_line(&c), app.zone_label(table.as_ref())),
        None => "Time not set".into(),
    };
    widgets::centred(ui, Font::Small, &date, theme::text2());
    ui.spacer(theme::SP4);
    widgets::rule(ui);

    let count = app.data.cities.len();
    if app.world.selected.is_some_and(|i| i >= count) {
        app.world.selected = None;
    }
    let bar_top = ui.h - BAR_H;
    let list_h = bar_top - widgets::y(ui);
    let here = local.map(|c| (c.day_number, app.offset));
    let (cities, selected, utc) = (&app.data.cities, &mut app.world.selected, app.now.utc);
    ui.scroll_area(list_h, |ui| {
        if cities.is_empty() {
            ui.empty_state("No cities");
        }
        for (i, city) in cities.iter().enumerate() {
            let there = table
                .as_ref()
                .and_then(|t| t.utc_to_local(t.find_zone(&city.zone)?, utc?));
            let chosen = *selected == Some(i);
            let (row, area) = widgets::list_row(ui, chosen, 0);
            if area.clicked {
                *selected = Some(i);
            }
            let (ink, dim) = if chosen {
                (theme::on_accent(), theme::on_accent())
            } else {
                (theme::fg(), theme::text2())
            };
            widgets::cell(ui, row, theme::SP4, Font::Body, &city.name, ink);
            let time = there.map_or(NO_TIME.into(), |t| timefmt::hm(t.time.hour, t.time.minute));
            widgets::cell_right(ui, row, theme::SP4, Font::Bold, &time, ink);
            if let (Some(t), Some((day, offset))) = (there, here) {
                let their_day = timefmt::civil(utc.unwrap_or(0) as i64 + t.utoff as i64).day_number;
                widgets::cell_right(
                    ui,
                    row,
                    OFFSET_END,
                    Font::Small,
                    &timefmt::offset_text(t.utoff - offset),
                    dim,
                );
                widgets::cell(
                    ui,
                    row,
                    row.w - DAY_START,
                    Font::Small,
                    timefmt::day_label(day, their_day),
                    dim,
                );
            }
        }
    });

    let selected = app.world.selected;
    let has_table = table.is_some();
    let mut action = None;
    if app.world.adding.is_none() {
        match ui.key_pressed().filter(|k| k.plain()).map(|k| k.code) {
            Some(key::UP) if count > 0 => app.world.selected = Some(selected.map_or(0, |i| i.saturating_sub(1))),
            Some(key::DOWN) if count > 0 => app.world.selected = Some(selected.map_or(0, |i| (i + 1).min(count - 1))),
            Some(key::DELETE) if selected.is_some() => action = Some(Action::Remove),
            _ => {}
        }
    }
    widgets::button_bar(ui, bar_top, |ui| {
        if ui.button_enabled("Add", has_table && count < MAX_CITIES) {
            action = Some(Action::Add);
        }
        if ui.button_enabled("Remove", selected.is_some()) {
            action = Some(Action::Remove);
        }
        ui.push_right(ui.button_width("Up") + theme::ROW_GAP + ui.button_width("Down"));
        if ui.button_enabled("Up", selected.is_some_and(|i| i > 0)) {
            action = Some(Action::Up);
        }
        if ui.button_enabled("Down", selected.is_some_and(|i| i + 1 < count)) {
            action = Some(Action::Down);
        }
    });
    match (action, selected) {
        (Some(Action::Add), _) => {
            app.world.adding = Some((String::new(), Some(0)));
            ui.request_frame();
        }
        (Some(Action::Remove), Some(i)) => {
            app.data.cities.remove(i);
            app.world.selected = None;
        }
        (Some(Action::Up), Some(i)) => {
            app.data.cities.swap(i, i - 1);
            app.world.selected = Some(i - 1);
        }
        (Some(Action::Down), Some(i)) => {
            app.data.cities.swap(i, i + 1);
            app.world.selected = Some(i + 1);
        }
        _ => {}
    }
    if matches!(action, Some(Action::Remove | Action::Up | Action::Down)) {
        app.save();
        ui.request_frame();
    }
    add_dialog(ui, app);
}

/// "Add city": the toolkit's picker over the city list of the time zone table. Drawn last.
fn add_dialog(ui: &mut Ui, app: &mut App) {
    let Some((query, picked)) = app.world.adding.as_mut() else {
        return;
    };
    let Some(table) = Table::new(&app.table) else { return };
    let now = app.now.utc.unwrap_or(0);
    let mut rows = zonepick::rows(&table, query, now);
    // the search also finds a country or a zone; a city whose name starts with what was typed comes first
    rows.sort_by_key(|r| !search::starts_with(r.city, query));
    let shown: Vec<PickRow> = rows
        .iter()
        .map(|r| PickRow {
            name: r.city,
            detail: r.country,
            value: &r.offset,
        })
        .collect();
    let words = PickTexts {
        title: "Add city",
        placeholder: "Search",
        none: "No cities found",
        confirm: "Add",
    };
    match ui.picker_dialog(&words, query, &shown, picked) {
        PickEvent::None => {}
        PickEvent::Typed => *picked = (!zonepick::rows(&table, query, now).is_empty()).then_some(0),
        PickEvent::Cancel => {
            app.world.adding = None;
            ui.request_frame();
        }
        PickEvent::Confirm => {
            let Some(row) = picked.and_then(|i| rows.get(i)) else {
                return;
            };
            let city = CityRef {
                zone: row.zone.into(),
                name: row.city.into(),
            };
            app.world.adding = None;
            if !app.data.cities.contains(&city) && app.data.cities.len() < MAX_CITIES {
                app.data.cities.push(city);
                app.world.selected = Some(app.data.cities.len() - 1);
                app.save();
            }
            ui.request_frame();
        }
    }
}
