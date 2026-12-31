//! The month view: the weeks of the month, Monday first, five or six of them.

use super::state::{Item, State};
use super::{color_of, draw_fit, lit, state_fill, weekend_ink, Action, Hits, Target};
use alloc::format;
use alloc::vec::Vec;
use calcore::date::{Date, DateTime, DAY};
use calcore::layout::{is_bar, week_bars};
use calcore::recur::Occurrence;
use calcore::text;
use meokit::gfx::{font_height, text_width, Font};
use meokit::ui::{theme, Area, Rect, Ui};

const HEAD_H: i32 = theme::DENSE_ROW_H;
/// The line of the day number.
const NUMBER_H: i32 = 18;
/// One event line and the gap under it.
const EVENT_H: i32 = 16;
const LINE_STEP: i32 = EVENT_H + 1;
/// Most lines of events in a day, "+N more" included.
const MAX_LINES: i32 = 3;
const STRIP_W: i32 = 3;
const MARGIN: i32 = 3;

/// The Monday the grid of `day`'s month starts on, and its number of weeks. Five at least, so that a February of
/// four weeks does not stretch.
pub fn grid(day: Date) -> (Date, i32) {
    let start = day.month_start();
    let first = start.week_start();
    let days = start.add_months(1).to_days() - first.to_days();
    (first, ((days + 6) / 7).max(5))
}

/// An event's line in a week, placed before the days are drawn: a day does not light up under an event.
struct Line {
    item: Item,
    r: Rect,
    /// The title of a longer bar stays in its first day.
    title_w: i32,
    first: i32,
    last: i32,
}

pub fn draw(ui: &mut Ui, state: &mut State, r: Rect) -> Option<Action> {
    let (first, weeks) = grid(state.day);
    let items = state.items(first, first.add_days(7 * weeks));
    let mut hits = Hits::default();
    let (grid_y, grid_h) = (r.y + HEAD_H, r.h - HEAD_H);
    let col_x = |i: i32| r.x + r.w * i / 7;
    let row_y = |i: i32| grid_y + grid_h * i / weeks;

    for i in 0..7 {
        let name = text::WEEKDAYS[i as usize];
        let y = r.y + (HEAD_H - font_height(Font::Small)) / 2;
        let color = if i >= 5 { weekend_ink() } else { theme::text2() };
        ui.canvas().text(Font::Small, col_x(i) + theme::SP3, y, name, color);
        ui.canvas().fill(col_x(i + 1) - theme::BORDER, r.y, theme::BORDER, HEAD_H, theme::line());
    }
    ui.canvas().fill(r.x, grid_y - theme::BORDER, r.w, theme::BORDER, theme::line());

    let today = state.today();
    let occs: Vec<Occurrence> = items.iter().map(|i| i.occ).collect();
    for week in 0..weeks {
        let monday = first.add_days(7 * week);
        let (y, h) = (row_y(week), row_y(week + 1) - row_y(week));

        let lines = ((h - NUMBER_H) / LINE_STEP).clamp(0, MAX_LINES);
        let bars = week_bars(&occs, DateTime::midnight(monday).to_secs());
        // events of each day, and the lines they would take
        let mut count = [0i32; 7];
        let mut deepest = [0i32; 7];
        for b in &bars {
            for d in b.first as usize..=b.last as usize {
                count[d] += 1;
                deepest[d] = deepest[d].max(b.lane as i32 + 1);
            }
        }
        // a day that cannot show them all gives its last line to "+N more"
        let room: [i32; 7] = core::array::from_fn(|d| if deepest[d] <= lines { lines } else { (lines - 1).max(0) });
        let mut shown = [0i32; 7];
        let mut placed = Vec::new();
        for b in &bars {
            let days = b.first as usize..=b.last as usize;
            if days.clone().any(|d| b.lane as i32 >= room[d]) {
                continue;
            }
            days.for_each(|d| shown[d] += 1);
            let left = col_x(b.first as i32) + if b.from_before { 0 } else { MARGIN };
            let right = col_x(b.last as i32 + 1) - if b.to_after { 0 } else { MARGIN };
            let line = Rect { x: left, y: y + NUMBER_H + b.lane as i32 * LINE_STEP, w: right - left, h: EVENT_H };
            let title_w = (col_x(b.first as i32 + 1) - MARGIN - left).min(line.w);
            placed.push(Line { item: items[b.occ], r: line, title_w, first: b.first as i32, last: b.last as i32 });
        }
        let more: [Option<(Rect, i32)>; 7] = core::array::from_fn(|d| {
            let hidden = count[d] - shown[d];
            let x = col_x(d as i32);
            let line = Rect { x: x + MARGIN + theme::SP3, y: y + NUMBER_H + room[d] * LINE_STEP, w: col_x(d as i32 + 1) - x - MARGIN - theme::SP3, h: EVENT_H };
            (hidden > 0 && lines > 0).then_some((line, hidden))
        });
        let (mx, my) = ui.mouse;
        let covered = placed.iter().any(|l| l.r.contains(mx, my)) || more.iter().flatten().any(|(r, _)| r.contains(mx, my));

        for d in 0..7 {
            let day = monday.add_days(d);
            let cell = Rect { x: col_x(d), y, w: col_x(d + 1) - col_x(d), h };
            if day.month != state.day.month {
                ui.canvas().fill(cell.x, cell.y, cell.w, cell.h, theme::bar_bg());
            }
            let area = hits.target(ui, cell, Target::Day(day));
            let fill = state_fill(&area).filter(|_| !covered);
            if let Some(fill) = fill {
                ui.canvas().fill(cell.x, cell.y, cell.w, cell.h, fill);
            }
            ui.canvas().fill(cell.x + cell.w - theme::BORDER, cell.y, theme::BORDER, cell.h, theme::line());
            ui.canvas().fill(cell.x, cell.y + cell.h - theme::BORDER, cell.w, theme::BORDER, theme::line());
            day_number(ui, cell, day, state, today, fill.is_some());
        }

        for l in &placed {
            let area = hits.target(ui, l.r, Target::Event(l.item));
            event_line(ui, state, l, &area);
            for d in l.first + 1..=l.last {
                ui.canvas().fill(col_x(d) - theme::BORDER, l.r.y, theme::BORDER, l.r.h, theme::line());
            }
        }
        for (d, (line, hidden)) in more.iter().enumerate().filter_map(|(d, m)| m.map(|m| (d, m))) {
            let area = hits.target(ui, line, Target::More(monday.add_days(d as i32)));
            let fill = state_fill(&area);
            if let Some(fill) = fill {
                ui.canvas().fill(line.x, line.y, line.w, line.h, fill);
            }
            let ink = if fill.is_some() { theme::fg() } else { theme::text2() };
            draw_fit(ui, Font::Small, line, &format!("+{hidden} more"), ink);
        }
        for d in 0..7 {
            if today == Some(monday.add_days(d)) {
                let w = col_x(d + 1) - col_x(d) - theme::BORDER;
                ui.canvas().border(col_x(d), y, w, h - theme::BORDER, theme::RADIUS_NONE, theme::BORDER, theme::accent());
            }
        }
    }
    hits.0
}

/// The number of a day; the first of the month in view names the month, today is filled. `lit`: the day has the
/// hover or pressed fill, on which secondary text is drawn in the text colour.
fn day_number(ui: &mut Ui, cell: Rect, day: Date, state: &State, today: Option<Date>, lit: bool) {
    let in_month = day.month == state.day.month;
    let label = if in_month && day.day == 1 {
        format!("{} 1", text::month_short(day.month))
    } else {
        format!("{}", day.day)
    };
    let x = cell.x + theme::SP3;
    let y = cell.y + (NUMBER_H - font_height(Font::Small)) / 2;
    if today == Some(day) {
        let w = text_width(Font::Small, &label) + 2 * theme::SP3;
        ui.canvas().fill(x - theme::SP2, cell.y + theme::BORDER, w, NUMBER_H - theme::BORDER, theme::accent());
        ui.canvas().text(Font::Small, x - theme::SP2 + theme::SP3, y, &label, theme::on_accent());
    } else {
        ui.canvas().text(Font::Small, x, y, &label, if in_month || lit { theme::fg() } else { theme::text2() });
    }
}

/// A filled bar for a whole-day or multi-day event; a colour strip, the time and the title otherwise.
fn event_line(ui: &mut Ui, state: &State, line: &Line, area: &Area) {
    let (item, r, title_w) = (line.item, line.r, line.title_w);
    let color = color_of(state.conf.calendars[item.cal].color);
    let title = state.title(&item);
    if is_bar(&item.occ) {
        ui.canvas().fill(r.x, r.y, r.w, r.h, lit(color, area));
        draw_fit(ui, Font::Small, Rect { x: r.x + theme::SP2, w: title_w - 2 * theme::SP2, ..r }, title, theme::on_accent());
    } else {
        let fill = state_fill(area);
        if let Some(fill) = fill {
            ui.canvas().fill(r.x, r.y, r.w, r.h, fill);
        }
        ui.canvas().fill(r.x, r.y, STRIP_W, r.h, color);
        let x = r.x + STRIP_W + theme::SP2;
        let time = text::time_of(item.occ.start.rem_euclid(DAY));
        let ink = if fill.is_some() { theme::fg() } else { theme::text2() };
        draw_fit(ui, Font::Small, Rect { x, w: r.x + r.w - x, ..r }, &time, ink);
        let x = x + text_width(Font::Small, &time) + theme::SP2;
        draw_fit(ui, Font::Small, Rect { x, w: r.x + r.w - x, ..r }, title, theme::fg());
    }
    if state.selected == Some(item) {
        ui.canvas().border(r.x, r.y, r.w, r.h, theme::RADIUS_NONE, theme::BORDER, theme::accent());
    }
}
