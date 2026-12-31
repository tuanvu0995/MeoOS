//! The Volumes view: the selected disk's bar, the table of its volumes, and the panel of one MeoOS can read.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::disks::{Check, CheckState, Disk, Part};
use meokit::gfx::{font_height, text_width, Color, Font, Surface};
use meokit::ui::{fit_text, theme, Rect, Ui};

use crate::words::{self, Content};

/// The space at the left and right of the page, and between its blocks.
pub const SIDE: i32 = 8;
pub const BLOCK_GAP: i32 = 6;
const HEADING_H: i32 = 20;
/// The bar: the 32 px of the parts inside 2 px of padding and the frame.
const BAR_H: i32 = 38;
const BAR_PAD: i32 = 2;
const PART_GAP: i32 = 2;
const PART_MIN_W: i32 = 4;
/// The fixed columns at the right of the table: format, size, state, with the space before each.
const COLUMNS: [i32; 3] = [96 + SIDE, 64 + SIDE, 96 + SIDE];
const SWATCH: i32 = 10;
/// The height of the panel with both of its rows.
const PANEL_H: i32 = 63;
const PANEL_LABEL_W: i32 = 40;
/// Unused space below this, or below a hundredth of the disk, is alignment and not shown.
const FREE_MIN: u64 = 8 << 20;

/// One part of the bar and one row of the table.
pub enum Row {
    Part(Part),
    Free(u64),
}

/// The partitions in the order they lie in, with the unused space between them.
pub fn rows(disk: &Disk, parts: &[Part]) -> Vec<Row> {
    let mut sorted: Vec<Part> = parts.to_vec();
    sorted.sort_by_key(|p| p.start);
    let least = FREE_MIN.max(disk.size / 100);
    let mut out = Vec::new();
    let mut end = 0;
    for p in sorted {
        if p.start.saturating_sub(end) >= least {
            out.push(Row::Free(p.start - end));
        }
        end = end.max(p.start.saturating_add(p.size));
        out.push(Row::Part(p));
    }
    if disk.size.saturating_sub(end) >= least {
        out.push(Row::Free(disk.size - end));
    }
    out
}

/// The row that is selected when a disk is opened: what is mounted, else Windows, else the largest.
pub fn first_choice(disk: &Disk, rows: &[Row]) -> Option<usize> {
    let part = |r: &Row| match r {
        Row::Part(p) => Some(p.clone()),
        Row::Free(_) => None,
    };
    let find = |want: &dyn Fn(&Part) -> bool| rows.iter().position(|r| part(r).is_some_and(|p| want(&p)));
    let largest = rows.iter().filter_map(part).map(|p| p.size).max().unwrap_or(0);
    find(&|p| words::state(disk, p) == "Mounted")
        .or_else(|| find(&|p| words::content(disk, p) == Content::Windows))
        .or_else(|| find(&|p| p.size == largest))
}

fn text(s: &mut Surface, font: Font, r: Rect, x: i32, room: i32, words: &str, color: Color) {
    s.text(font, x, r.y + (r.h - font_height(font)) / 2, &fit_text(font, words, room), color);
}

/// A bold name at the left and a dim figure at the right.
pub fn heading(ui: &mut Ui, name: &str, figure: &str) {
    let w = ui.width_available();
    let line = ui.place(w, HEADING_H);
    let r = Rect { x: line.x + SIDE, w: line.w - 2 * SIDE, ..line };
    let figure_w = text_width(Font::Body, figure);
    let s = ui.canvas();
    text(s, Font::Bold, r, r.x, r.w - figure_w - SIDE, name, theme::fg());
    text(s, Font::Body, r, r.x + r.w - figure_w, figure_w, figure, theme::text2());
}

/// The name, colour and size of a row.
fn looks(disk: &Disk, row: &Row) -> (String, Color, u64) {
    match row {
        Row::Part(p) => (words::volume(disk, p), words::color(disk, words::content(disk, p)), p.size),
        Row::Free(size) => (String::from("Free space"), words::color(disk, Content::Free), *size),
    }
}

/// The disk as a bar: every row as a part as wide as its share, with its name where it fits.
fn bar(ui: &mut Ui, disk: &Disk, rows: &[Row]) {
    let w = ui.width_available();
    let line = ui.place(w, BAR_H);
    let r = Rect { x: line.x + SIDE, w: line.w - 2 * SIDE, ..line };
    let s = ui.canvas();
    s.fill(r.x, r.y, r.w, r.h, theme::line());
    s.fill(r.x + theme::BORDER, r.y + theme::BORDER, r.w - 2 * theme::BORDER, r.h - 2 * theme::BORDER, theme::bg());
    let edge = theme::BORDER + BAR_PAD;
    let inner = Rect { x: r.x + edge, y: r.y + edge, w: r.w - 2 * edge, h: r.h - 2 * edge };
    let n = rows.len() as i32;
    // every part gets its least width; the rest is shared by size
    let shared = (inner.w - (n - 1).max(0) * PART_GAP - n * PART_MIN_W).max(0);
    let total: u64 = rows.iter().map(|row| looks(disk, row).2).sum::<u64>().max(1);
    let mut x = inner.x;
    let mut before = 0u64;
    for row in rows {
        let (name, color, size) = looks(disk, row);
        let at = |bytes: u64| (u128::from(bytes) * shared as u128 / u128::from(total)) as i32;
        let width = PART_MIN_W + at(before + size) - at(before);
        before += size;
        let cell = Rect { x, w: width, ..inner };
        s.fill(cell.x, cell.y, cell.w, cell.h, color);
        let name_w = text_width(Font::Small, &name);
        if matches!(row, Row::Part(_)) && name_w <= width - 2 * PART_GAP {
            // the light design writes on its dark grey parts in the background colour
            let ink = if color == theme::text2() && !theme::is_dark() { theme::bg() } else { theme::on_accent() };
            text(s, Font::Small, cell, cell.x + (width - name_w) / 2, name_w, &name, ink);
        }
        x += width + PART_GAP;
    }
}

/// The dim column titles with the line under them.
pub fn table_head(ui: &mut Ui, titles: impl FnOnce(&mut Surface, Rect)) {
    let w = ui.width_available();
    let line = ui.place(w, theme::HEAD_H + theme::BORDER);
    let r = Rect { x: line.x + SIDE, y: line.y, w: line.w - 2 * SIDE, h: theme::HEAD_H };
    let s = ui.canvas();
    titles(s, r);
    s.fill(r.x, r.y + r.h, r.w, theme::BORDER, theme::line());
}

/// The four columns of one line of the table.
fn columns(s: &mut Surface, r: Rect, name_x: i32, cells: [&str; 4], color: Color) {
    let mut x = r.x + r.w - COLUMNS.iter().sum::<i32>() - SIDE;
    let name_at = r.x + SIDE + name_x;
    text(s, Font::Body, r, name_at, x + SIDE - name_at, cells[0], color);
    for (cell, width) in cells[1..].iter().zip(COLUMNS) {
        text(s, Font::Body, r, x + SIDE, width - SIDE, cell, color);
        x += width;
    }
}

fn table(ui: &mut Ui, disk: &Disk, rows: &[Row], selected: &mut Option<usize>) {
    table_head(ui, |s, r| columns(s, r, 0, ["Volume", "Format", "Size", "State"], theme::text2()));
    ui.spaced_rows(rows.len(), selected, SIDE, |s, i, r, accent| {
        let (name, color, size) = looks(disk, &rows[i]);
        let ink = if accent { theme::on_accent() } else { theme::fg() };
        let y = r.y + (r.h - SWATCH) / 2;
        s.fill(r.x + SIDE, y, SWATCH, SWATCH, theme::line());
        s.fill(r.x + SIDE + theme::BORDER, y + theme::BORDER, SWATCH - 2 * theme::BORDER, SWATCH - 2 * theme::BORDER, color);
        let (format, state) = match &rows[i] {
            Row::Part(p) => (words::format_of(disk, p), words::state(disk, p)),
            Row::Free(_) => ("--", "--"),
        };
        columns(s, r, SWATCH + SIDE, [&name, format, &words::size(size), state], ink);
    });
}

/// What the last check said about the volume mounted at `at`; `None` when none was made since startup.
fn last_check(check: Option<&Check>, at: &str) -> Option<String> {
    check.filter(|c| c.at == at).map(|c| match c.state {
        CheckState::Running => String::from("Running"),
        CheckState::Done if c.damaged == 0 => String::from("No errors"),
        CheckState::Done => format!("{} damaged blocks", c.damaged),
        CheckState::Cancelled => String::from("Stopped"),
        CheckState::Failed => String::from("Not finished"),
    })
}

/// The panel of a mounted volume, with a row for each figure that is known; none, no panel. `space` is the
/// system volume's total and used bytes: no file system call answers for another volume.
fn panel(ui: &mut Ui, disk: &Disk, part: &Part, space: Option<(u64, u64)>, check: Option<&Check>) {
    let at = if disk.system { "/" } else { part.mounted.as_deref().unwrap_or("") };
    if at.is_empty() || words::content(disk, part) == Content::Slot {
        return;
    }
    let space = space.filter(|_| disk.system);
    let checked = last_check(check, at);
    if space.is_none() && checked.is_none() {
        return;
    }
    let height = PANEL_H - if space.is_none() { theme::CTRL_H } else { 0 } - if checked.is_none() { theme::ROW_H } else { 0 };
    ui.spacer(BLOCK_GAP);
    let color = words::color(disk, words::content(disk, part));
    let w = ui.width_available();
    let line = ui.place(0, 0);
    ui.region(Rect { x: line.x + SIDE, y: line.y, w: w - 2 * SIDE, h: height + BLOCK_GAP * 3 }, |ui| {
        ui.group(&words::volume(disk, part), height, |ui| {
            if let Some((total, used)) = space {
                let percent = (used * 100 / total.max(1)) as i32;
                let figure = format!("{} / {}", words::size(used), words::size(total));
                ui.meter_columns(PANEL_LABEL_W, theme::CTRL_H, "Used", percent, &figure, color);
            }
            if let Some(checked) = &checked {
                ui.value_row("Last check", checked);
            }
        });
    });
    ui.spacer(height + BLOCK_GAP * 3);
}

/// The page of a disk. `parts` is `None` when its partitions cannot be read.
pub fn page(ui: &mut Ui, disk: &Disk, name: &str, rows: Option<&[Row]>, selected: &mut Option<usize>, space: Option<(u64, u64)>, check: Option<&Check>) {
    ui.spacer(BLOCK_GAP);
    heading(ui, &words::heading(disk, name), &format!("{}, {}", words::size(disk.size), words::bus(disk)));
    ui.spacer(BLOCK_GAP);
    let Some(rows) = rows else {
        let w = ui.width_available();
        let line = ui.place(w, theme::ROW_H);
        ui.canvas().text(Font::Body, line.x + SIDE, line.y, "The partitions of this disk cannot be read.", theme::fg());
        return;
    };
    bar(ui, disk, rows);
    ui.spacer(BLOCK_GAP);
    table(ui, disk, rows, selected);
    if let Some(Row::Part(p)) = selected.and_then(|i| rows.get(i)) {
        panel(ui, disk, p, space, check);
    }
}
