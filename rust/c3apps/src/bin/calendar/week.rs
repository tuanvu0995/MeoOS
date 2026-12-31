//! The week and day views: an "all day" row over a time grid of the whole day that scrolls.

use super::state::{Item, State};
use super::{color_of, draw_fit, lit, state_fill, weekend_ink, Action, Hits, Target};
use alloc::format;
use alloc::vec::Vec;
use calcore::date::{Date, DateTime, DAY};
use calcore::layout::{day_blocks, is_bar, week_bars};
use calcore::recur::Occurrence;
use calcore::text;
use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::ui::{theme, Area, Rect, Ui};

const HOUR_H: i32 = 30;
/// The hour column.
const GUTTER_W: i32 = 58;
const HEAD_H: i32 = 22;
const ALL_DAY_H: i32 = 22;
const BAR_H: i32 = 16;
/// Most lines of the "all day" row.
const ALL_DAY_LINES: i32 = 4;
/// The least time a block is drawn for: half an hour.
const MIN_SECS: i32 = 1800;
/// A line of text in a block.
const TEXT_H: i32 = 16;
/// The hour at the top when the view opens.
const FIRST_HOUR: i32 = 7;
/// How strong the hour lines are (of 255).
const HOUR_LINE_ALPHA: u32 = 140;

fn hour_line() -> Color {
    (theme::line() & 0x00FF_FFFF) | HOUR_LINE_ALPHA << 24
}

/// Draws `days` days from `first` in `r`. `opened` is set once the grid was scrolled to the morning.
pub fn draw(ui: &mut Ui, state: &mut State, r: Rect, first: Date, days: i32, opened: &mut bool) -> Option<Action> {
    let items = state.items(first, first.add_days(days));
    let occs: Vec<Occurrence> = items.iter().map(|i| i.occ).collect();
    let mut hits = Hits::default();
    let grid_x = r.x + GUTTER_W;
    let first_secs = DateTime::midnight(first).to_secs();
    // whole-day events, and those that cross midnight
    let bars: Vec<_> = week_bars(&occs, first_secs).into_iter().filter(|b| is_bar(&occs[b.occ]) && (b.first as i32) < days).collect();
    let lanes = bars.iter().map(|b| b.lane as i32 + 1).max().unwrap_or(1).clamp(1, ALL_DAY_LINES);
    let band = ALL_DAY_H + (lanes - 1) * (BAR_H + 1);
    let head = if days > 1 { HEAD_H } else { 0 };
    // the head and the "all day" row leave the room of the grid's scroll bar, so that the columns line up
    let bar_w = if 24 * HOUR_H > r.h - head - band { theme::SCROLL_W } else { 0 };
    let grid_w = r.w - GUTTER_W - bar_w;
    let col_x = move |i: i32| grid_x + grid_w * i / days;
    let today = state.today();
    let line = theme::line();

    // the names of the days, for a week
    let mut y = r.y;
    if days > 1 {
        for i in 0..days {
            let day = first.add_days(i);
            let label = format!("{} {}", text::WEEKDAYS[day.weekday().index() as usize], day.day);
            let (x, w) = (col_x(i), col_x(i + 1) - col_x(i));
            let ty = y + (HEAD_H - font_height(Font::Small)) / 2;
            let name = hits.target(ui, Rect { x, y, w, h: HEAD_H }, Target::More(day));
            if today == Some(day) {
                ui.canvas().fill(x, y, w, HEAD_H, theme::accent());
                ui.canvas().text(Font::Small, x + theme::SP3, ty, &label, theme::on_accent());
            } else {
                if let Some(fill) = state_fill(&name) {
                    ui.canvas().fill(x, y, w, HEAD_H, fill);
                }
                let color = if day.weekday().index() >= 5 { weekend_ink() } else { theme::fg() };
                draw_fit(ui, Font::Small, Rect { x: x + theme::SP3, y, w: w - theme::SP3, h: HEAD_H }, &label, color);
            }
            ui.canvas().fill(x + w - theme::BORDER, y, theme::BORDER, HEAD_H, line);
        }
        ui.canvas().fill(grid_x - theme::BORDER, y, theme::BORDER, HEAD_H, line);
        y += HEAD_H;
        ui.canvas().fill(r.x, y - theme::BORDER, r.w, theme::BORDER, line);
    }

    let label = "all day";
    let label_x = grid_x - theme::SP3 - text_width(Font::Small, label);
    ui.canvas().text(Font::Small, label_x, y + (ALL_DAY_H - font_height(Font::Small)) / 2, label, theme::text2());
    ui.canvas().fill(grid_x - theme::BORDER, y, theme::BORDER, band, line);
    let placed: Vec<(Item, Rect)> = bars
        .iter()
        .filter(|b| (b.lane as i32) < ALL_DAY_LINES)
        .map(|b| {
            let x = col_x(b.first as i32) + 2;
            let right = col_x((b.last as i32 + 1).min(days)) - 3;
            (items[b.occ], Rect { x, y: y + 3 + b.lane as i32 * (BAR_H + 1), w: right - x, h: BAR_H })
        })
        .collect();
    let (mx, my) = ui.mouse;
    let covered = placed.iter().any(|(_, r)| r.contains(mx, my));
    for i in 0..days {
        let cell = Rect { x: col_x(i), y, w: col_x(i + 1) - col_x(i), h: band };
        let area = hits.target(ui, cell, Target::Day(first.add_days(i)));
        if let Some(fill) = state_fill(&area).filter(|_| !covered) {
            ui.canvas().fill(cell.x, cell.y, cell.w, cell.h, fill);
        }
        ui.canvas().fill(col_x(i + 1) - theme::BORDER, y, theme::BORDER, band, line);
    }
    for (item, bar) in placed {
        let area = hits.target(ui, bar, Target::Event(item));
        ui.canvas().fill(bar.x, bar.y, bar.w, bar.h, lit(color_of(state.conf.calendars[item.cal].color), &area));
        draw_fit(ui, Font::Small, Rect { x: bar.x + theme::SP2, w: bar.w - theme::SP2, ..bar }, state.title(&item), theme::on_accent());
        outline_selected(ui, state, item, bar);
    }
    y += band;
    ui.canvas().fill(r.x, y - theme::BORDER, r.w, theme::BORDER, line);

    // the time grid
    let height = r.y + r.h - y;
    let mut action = hits.0;
    let now = state.clock.local();
    ui.region(Rect { x: r.x, y, w: r.w, h: height }, |ui| {
        ui.scroll_view(height, 24 * HOUR_H, HOUR_H, |ui, view| {
            if !*opened {
                view.offset = (FIRST_HOUR * HOUR_H).min(24 * HOUR_H - height).max(0);
                *opened = true;
                ui.request_frame();
            }
            let shown = view.rect;
            let mut hits = Hits::default();
            let top = view.screen_y(0);
            for i in 0..days {
                if days > 1 && first.add_days(i).weekday().index() >= 5 {
                    ui.canvas().fill(col_x(i), top, col_x(i + 1) - col_x(i), 24 * HOUR_H, theme::bar_bg());
                }
            }
            for hour in 0..24 {
                let y = view.screen_y(hour * HOUR_H);
                ui.canvas().fill(grid_x, y + HOUR_H - theme::BORDER, grid_w, theme::BORDER, hour_line());
                let label = format!("{hour:02}:00");
                let x = grid_x - theme::SP3 - text_width(Font::Small, &label);
                ui.canvas().text(Font::Small, x, y + (TEXT_H - font_height(Font::Small)) / 2, &label, theme::text2());
            }
            ui.canvas().fill(grid_x - theme::BORDER, top, theme::BORDER, 24 * HOUR_H, line);
            for i in 0..days {
                let day = first.add_days(i);
                let (x, w) = (col_x(i), col_x(i + 1) - col_x(i));
                ui.canvas().fill(x + w - theme::BORDER, top, theme::BORDER, 24 * HOUR_H, line);
                let day_start = first_secs + i as i64 * DAY;
                let blocks: Vec<(Item, Rect)> = day_blocks(&occs, day_start, MIN_SECS)
                    .into_iter()
                    .map(|b| {
                        let (inner_x, inner_w) = (x + 2, w - 5);
                        let left = inner_x + inner_w * b.column as i32 / b.columns as i32;
                        let right = inner_x + inner_w * (b.column as i32 + 1) / b.columns as i32;
                        let gap = if b.column + 1 < b.columns { 1 } else { 0 };
                        let y = view.screen_y(b.top * HOUR_H / 3600);
                        let bottom = view.screen_y(b.bottom * HOUR_H / 3600);
                        (items[b.occ], Rect { x: left, y, w: (right - left - gap).max(1), h: (bottom - y - 1).max(1) })
                    })
                    .collect();
                let (mx, my) = ui.mouse;
                let covered = blocks.iter().any(|(_, r)| r.contains(mx, my));
                for slot in 0..48 {
                    let r = Rect { x, y: view.screen_y(slot * HOUR_H / 2), w, h: HOUR_H / 2 };
                    let area = hits.target(ui, within(r, shown), Target::Slot(day, slot as i64 * 1800));
                    if let Some(fill) = state_fill(&area).filter(|_| !covered) {
                        // the lines at the right and under the hour stay
                        let under = if slot % 2 == 1 { theme::BORDER } else { 0 };
                        ui.canvas().fill(r.x, r.y, r.w - theme::BORDER, r.h - under, fill);
                    }
                }
                for (item, r) in blocks {
                    let area = hits.target(ui, within(r, shown), Target::Event(item));
                    block(ui, state, item, r, &area);
                }
                if let Some(now) = now.filter(|n| *n >= day_start && *n < day_start + DAY) {
                    let y = view.screen_y((now - day_start) as i32 * HOUR_H / 3600);
                    ui.canvas().fill(x, y, w, 2 * theme::BORDER, theme::text_red());
                }
            }
            action = action.take().or_else(|| hits.0.take());
        });
    });
    action
}

/// The part of `r` that the scroll area shows: the pointer reaches no other.
fn within(r: Rect, shown: Rect) -> Rect {
    let top = r.y.max(shown.y);
    Rect { y: top, h: ((r.y + r.h).min(shown.y + shown.h) - top).max(0), ..r }
}

fn outline_selected(ui: &mut Ui, state: &State, item: Item, r: Rect) {
    if state.selected == Some(item) {
        ui.canvas().border(r.x - 1, r.y - 1, r.w + 2, r.h + 2, theme::RADIUS_NONE, 2 * theme::BORDER, theme::accent());
    }
}

/// A timed event as a filled block in its calendar's colour: the title, and the times when there is room.
fn block(ui: &mut Ui, state: &State, item: Item, r: Rect, area: &Area) {
    ui.canvas().fill(r.x, r.y, r.w, r.h, lit(color_of(state.conf.calendars[item.cal].color), area));
    let text_w = r.w - theme::SP2 - theme::SP2;
    let title = meokit::ui::fit_text(Font::Small, state.title(&item), text_w);
    let line_h = TEXT_H.min(r.h);
    if text_w > 0 {
        ui.canvas().text(Font::Small, r.x + theme::SP2, r.y + (line_h - font_height(Font::Small)) / 2, &title, theme::on_accent());
    }
    // the times only where the whole line fits: both, else the start, never a cut one
    if r.h >= 2 * TEXT_H {
        let start = text::time_of(item.occ.start.rem_euclid(DAY));
        let both = format!("{start}-{}", text::time_of(item.occ.end.rem_euclid(DAY)));
        if let Some(times) = [both, start].iter().find(|t| text_width(Font::Small, t) <= text_w) {
            let y = r.y + TEXT_H + (TEXT_H - font_height(Font::Small)) / 2;
            ui.canvas().text(Font::Small, r.x + theme::SP2, y, times, theme::on_accent());
        }
    }
    outline_selected(ui, state, item, r);
}
