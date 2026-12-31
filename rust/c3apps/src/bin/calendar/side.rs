//! The sidebar (mini month, calendar list) and the detail pane of the day view.

use super::state::{Item, State};
use super::{color_of, draw_fit, lit, month, state_fill, Action};
use alloc::format;
use alloc::string::String;
use calcore::conf::View;
use calcore::date::{Date, DateTime, DAY};
use calcore::text;
use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::ui::{theme, wrap_text, Rect, Ui};

pub const SIDEBAR_W: i32 = 168;
/// The detail pane: as wide as designed where the window allows it.
const DETAIL_W: i32 = 260;
const DETAIL_MIN_W: i32 = 240;
const MINI_HEAD_H: i32 = 20;
const MINI_NAME_H: i32 = 16;
const MINI_ROW: i32 = 19;
/// The 10 px "back" and "fwd" icons beside the month's name.
const STEP_ICON: i32 = 10;
const SWATCH: i32 = 10;
/// The label column of the detail pane, and the height of its rows.
const LABEL_W: i32 = 76;
const ROW_STEP: i32 = theme::ROW_H;
/// A line of the notes under the rows.
const NOTE_STEP: i32 = 18;
const FOOT_H: i32 = theme::CTRL_H + 2 * theme::SP3 + theme::BORDER;

/// The width of the detail pane in a window part `w` wide.
pub fn detail_width(w: i32) -> i32 {
    (w * 2 / 5).clamp(DETAIL_MIN_W, DETAIL_W)
}

pub fn sidebar(ui: &mut Ui, state: &mut State, r: Rect) -> Option<Action> {
    let mut action = None;
    ui.canvas().fill(r.x, r.y, r.w, r.h, theme::bar_bg());
    ui.canvas().fill(r.x + r.w - theme::BORDER, r.y, theme::BORDER, r.h, theme::line());
    let mut y = r.y + theme::SP3;
    y = mini_month(ui, state, Rect { x: r.x + theme::SP4, y, w: r.w - 2 * theme::SP4 - theme::BORDER, h: 0 }, &mut action);
    y += theme::SP4;
    ui.canvas().fill(r.x, y, r.w - theme::BORDER, theme::BORDER, theme::line());
    y += theme::SP2;

    // the calendars, as many as fit
    for (i, entry) in state.conf.calendars.iter().enumerate() {
        if y + theme::ROW_H > r.y + r.h {
            break;
        }
        let row = Rect { x: r.x, y, w: r.w - theme::BORDER, h: theme::ROW_H };
        let area = ui.area(row);
        let fill = state_fill(&area);
        if let Some(fill) = fill {
            ui.canvas().fill(row.x, row.y, row.w, row.h, fill);
        }
        let color = color_of(entry.color);
        let (sx, sy) = (row.x + theme::SP4, row.y + (row.h - SWATCH) / 2);
        if entry.shown {
            ui.canvas().fill(sx, sy, SWATCH, SWATCH, color);
        } else {
            ui.canvas().border(sx, sy, SWATCH, SWATCH, theme::RADIUS_NONE, theme::BORDER, theme::line());
        }
        let name_x = sx + SWATCH + theme::SP3;
        let name = Rect { x: name_x, y: row.y, w: row.x + row.w - name_x - theme::SP2, h: row.h };
        let ink = if state.cals[i].locked { theme::text_red() } else if entry.shown || fill.is_some() { theme::fg() } else { theme::text2() };
        draw_fit(ui, Font::Small, name, &entry.name, ink);
        if area.clicked {
            action = Some(Action::ToggleCalendar(i));
        } else if area.menu {
            action = Some(Action::CalendarMenu(i, ui.mouse.0, ui.mouse.1));
        }
        y += theme::ROW_H;
    }

    action
}

/// The month of the day in view with a mark under every day that has events. Returns the y under it.
fn mini_month(ui: &mut Ui, state: &mut State, r: Rect, action: &mut Option<Action>) -> i32 {
    let small = font_height(Font::Small);
    let (first, weeks) = month::grid(state.day);
    let items = state.items(first, first.add_days(7 * weeks));
    let col_x = |i: i32| r.x + r.w * i / 7;
    let mut y = r.y;

    let title = format!("{} {}", text::month_short(state.day.month), state.day.year);
    ui.canvas().text(Font::Bold, r.x, y + (MINI_HEAD_H - font_height(Font::Bold)) / 2, &title, theme::fg());
    let step_w = STEP_ICON + theme::SP3;
    for (i, (glyph, by)) in [("back", -1), ("fwd", 1)].into_iter().enumerate() {
        let place = Rect { x: r.x + r.w - (2 - i as i32) * step_w, y, w: step_w, h: MINI_HEAD_H };
        let area = ui.area(place);
        if let Some(fill) = state_fill(&area) {
            ui.canvas().fill(place.x, place.y, place.w, place.h, fill);
        }
        let ink = if area.hover { theme::fg() } else { theme::text2() };
        ui.canvas().icon10(glyph, place.x + theme::SP2, y + (MINI_HEAD_H - STEP_ICON) / 2, ink);
        if area.clicked {
            *action = Some(Action::Go(state.day.add_months(by)));
        }
    }
    y += MINI_HEAD_H;
    for (i, name) in text::WEEKDAYS.iter().enumerate() {
        let x = col_x(i as i32) + (r.w / 7 - theme::SMALL_CELL_W) / 2;
        ui.canvas().text(Font::Small, x, y + (MINI_NAME_H - small) / 2, &name[..1], theme::text2());
    }
    y += MINI_NAME_H;

    // the days that have an event
    let start = DateTime::midnight(first).to_secs();
    let mut busy = 0u64;
    for item in items.iter() {
        let from = (item.occ.start - start).div_euclid(DAY).max(0);
        let to = ((item.occ.end - 1).max(item.occ.start) - start).div_euclid(DAY).min(7 * weeks as i64 - 1);
        (from..=to).for_each(|d| busy |= 1 << d);
    }

    let today = state.today();
    let week_of_view: Option<Date> = (state.conf.view == View::Week).then(|| state.day.week_start());
    for i in 0..7 * weeks {
        let day = first.add_days(i);
        let (x, w) = (col_x(i % 7), col_x(i % 7 + 1) - col_x(i % 7));
        let cell = Rect { x, y: y + i / 7 * MINI_ROW, w, h: MINI_ROW - 1 };
        let area = ui.area(cell);
        // the week in view already has the hover fill: a day of it takes the line fill under the pointer
        let in_view = week_of_view == Some(day.week_start());
        let fill = match state_fill(&area) {
            Some(_) if in_view => Some(theme::line()),
            None if in_view => Some(theme::hover_bg()),
            fill => fill,
        };
        if let Some(fill) = fill {
            ui.canvas().fill(cell.x, cell.y, cell.w, cell.h, fill);
        }
        let label = format!("{}", day.day);
        let tx = cell.x + (cell.w - text_width(Font::Small, &label)) / 2;
        let ty = cell.y + (cell.h - small) / 2 - 1;
        if today == Some(day) {
            ui.canvas().fill(cell.x, cell.y, cell.w, cell.h, lit(theme::accent(), &area));
            ui.canvas().text(Font::Small, tx, ty, &label, theme::on_accent());
        } else {
            let color: Color = if day.month == state.day.month { theme::fg() } else { theme::disabled_fg() };
            ui.canvas().text(Font::Small, tx, ty, &label, color);
            if busy & (1 << i) != 0 {
                let mark = if theme::is_dark() { theme::teal() } else { theme::text_teal() };
                ui.canvas().fill(cell.x + (cell.w - 4) / 2, cell.y + cell.h - 2, 4, 2, mark);
            }
        }
        if area.clicked {
            *action = Some(Action::Go(day));
        }
    }
    y + weeks * MINI_ROW
}

/// The date line and the hours of an occurrence.
fn when(item: &Item) -> (String, String) {
    let o = &item.occ;
    let date = |secs: i64| DateTime::from_secs(secs).date;
    let (first, last) = (date(o.start), date((o.end - 1).max(o.start)));
    if o.all_day {
        let until = if last > first { text::day_line(last) } else { "All day".into() };
        (text::day_line(first), until)
    } else if first == last || o.end == (o.start.div_euclid(DAY) + 1) * DAY {
        (text::day_line(first), format!("{} - {}", text::time_of(o.start), text::time_of(o.end)))
    } else {
        (format!("{} {}", text::day_line(first), text::time_of(o.start)), format!("{} {}", text::day_line(date(o.end)), text::time_of(o.end)))
    }
}

/// What the day view says about the selected event.
pub fn detail(ui: &mut Ui, state: &mut State, r: Rect) -> Option<Action> {
    ui.canvas().fill(r.x, r.y, theme::BORDER, r.h, theme::line());
    let item = state.selected?;
    let ev = state.event(&item)?;
    let pad = theme::SP5;
    let x = r.x + pad;
    let width = r.w - 2 * pad;
    let foot_y = r.y + r.h - FOOT_H;
    let small = font_height(Font::Small);
    let mut y = r.y + theme::SP4;

    for line in wrap_text(Font::Bold, state.title(&item), width).iter().take(3) {
        ui.canvas().text(Font::Bold, x, y, line, theme::fg());
        y += font_height(Font::Bold);
    }
    y += theme::SP4;

    let (day, hours) = when(&item);
    let calendar = &state.conf.calendars[item.cal];
    // a replaced occurrence has no rule of its own: it is part of a series all the same
    let repeat = match &ev.rule {
        Some(rule) => text::repeat_line(rule, ev.start.at.date),
        None if ev.more().recurrence_id.is_some() => "Changed occurrence".into(),
        None if ev.has_foreign_rule() => "(custom)".into(),
        None => "Never".into(),
    };
    let reminder = ev.more().alarms.first().map_or("None".into(), |a| text::reminder_line(a.trigger));
    let rows = [
        ("When", day),
        ("", hours),
        ("Calendar", calendar.name.clone()),
        ("Repeat", repeat),
        ("Reminder", reminder),
        ("Location", ev.location.clone()),
    ];
    for (label, value) in rows {
        if value.is_empty() {
            continue;
        }
        let mut vx = x + LABEL_W;
        if y + ROW_STEP > foot_y {
            break;
        }
        ui.canvas().text(Font::Small, x, y, label, theme::text2());
        if label == "Calendar" {
            ui.canvas().fill(vx, y + (small - SWATCH) / 2, SWATCH, SWATCH, color_of(calendar.color));
            vx += SWATCH + theme::SP3;
        }
        for line in wrap_text(Font::Small, &value, x + width - vx).iter().take(5) {
            ui.canvas().text(Font::Small, vx, y, line, theme::fg());
            y += ROW_STEP;
        }
    }
    if !ev.description.is_empty() && y + ROW_STEP < foot_y {
        ui.canvas().fill(x, y, width, theme::BORDER, theme::line());
        y += theme::SP4;
        for line in wrap_text(Font::Small, &ev.description, width) {
            if y + small > foot_y {
                break;
            }
            ui.canvas().text(Font::Small, x, y, &line, theme::fg());
            y += NOTE_STEP;
        }
    }

    let mut action = None;
    ui.canvas().fill(r.x, foot_y, r.w, theme::BORDER, theme::line());
    let foot = Rect { x, y: foot_y + theme::BORDER + theme::SP3, w: width, h: theme::CTRL_H };
    ui.region(foot, |ui| {
        ui.row(|ui| {
            if ui.button("Edit") {
                action = Some(Action::Edit(item));
            }
            if ui.button("Duplicate") {
                action = Some(Action::Duplicate(item));
            }
            ui.push_right(ui.button_width("Delete"));
            if ui.danger_button("Delete") {
                action = Some(Action::Delete(item));
            }
        });
    });
    action
}
