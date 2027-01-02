//! Calculator: a running bill, like a paper tape. Each line has an operator and an expression; Enter adds it to
//! the total. docs/apps/calculator.md describes the app.
//!
//! `dec.rs` (exact decimal numbers), `expr.rs` (the expression of a line) and `bill.rs` (lines, total, undo,
//! the copied and exported text) need no screen and are tested on the host (`hosttest.rs`); this file draws the
//! window and takes the keyboard and the menus.
#![no_std]
#![no_main]

extern crate alloc;

mod bill;
mod dec;
mod expr;

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use bill::{Bill, Op};
use meokit::chooser::{self, Answer, Chooser, Filter};
use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::ui::{self, fit_text, key, theme, Menu, Rect, ScrollView, Ui};
use meokit::{fs, sys};

const WIDTH: i32 = 320;
const HEIGHT: i32 = 432;
const MIN_W: i32 = 240;
const MIN_H: i32 = 200;

/// One line of the bill.
const ROW_H: i32 = 20;
/// Left and right padding of a line, and the gap between its operator, expression and value.
const PAD_X: i32 = 8;
const GAP: i32 = 8;
/// The operator column.
const OP_W: i32 = 7;
/// Where the expression starts: 23, as the message under a line.
const EXPR_X: i32 = PAD_X + OP_W + GAP;
/// Above the first line and below the total.
const ROLL_TOP: i32 = 4;
const ROLL_BOTTOM: i32 = 6;
/// The dashed line under the lines: its distance from them, then the space down to the total.
const RULE_GAP: i32 = 6;
const TOTAL_GAP: i32 = 4;
/// The total's line and the gap between "=" and it.
const TOTAL_H: i32 = 32;
const EQUALS_GAP: i32 = 12;
/// The caret: 1 by 14, 3 down from the top of the line.
const CARET_H: i32 = 14;
const CARET_Y: i32 = 3;
/// The footer under the bill, below its 1 px line, and the Copy button in it.
const FOOTER_H: i32 = 28;
const COPY_W: i32 = 64;
/// How long the button says "Copied".
const COPIED_MS: u32 = 2000;
/// The dashed line: dash and gap.
const DASH: i32 = 3;
const DASH_GAP: i32 = 2;

const FILTER: Filter = Filter::Only("CSV", "csv");

/// What the window waits for or shows above itself.
enum Modal {
    None,
    Saving(Chooser),
    Failed(String),
}

struct App {
    bill: Bill,
    modal: Modal,
    /// When Copy was pressed, while the button says "Copied".
    copied_at: Option<u32>,
    /// Scroll to the end of the bill in the next frame: the typed line and the total stay in sight.
    follow: bool,
}

/// The colour of an operator: taking away is red, multiplying and dividing pink, adding dim.
fn op_color(op: Op) -> Color {
    match op {
        Op::Sub => theme::text_red(),
        Op::Mul | Op::Div => theme::text_pink(),
        Op::Add => theme::text2(),
    }
}

impl App {
    fn new() -> App {
        App { bill: Bill::new(), modal: Modal::None, copied_at: None, follow: true }
    }

    fn frame(&mut self, ui: &mut Ui) {
        ui.min_size(MIN_W, MIN_H);
        self.menus(ui);
        ui.edge_to_edge();
        let free = matches!(self.modal, Modal::None) && !ui.modal_open();
        if free {
            self.menu_choices(ui);
            self.keys(ui);
            ui.text_input_active(false);
        }
        if matches!(self.modal, Modal::Saving(_)) {
            ui.ignore_input();
        }
        let w = ui.width_available();
        let h = ui.height_available();
        let roll = ui.place(w, h - FOOTER_H - theme::BORDER);
        self.roll(ui, roll);
        let footer = ui.place(w, FOOTER_H + theme::BORDER);
        self.footer(ui, footer);
        self.dialogs(ui);
    }

    fn menus(&mut self, ui: &mut Ui) {
        let b = &self.bill;
        ui.menubar(
            "Calculator",
            &[
                Menu::new("File").item("Export CSV...", "Ctrl+E"),
                Menu::new("Edit")
                    .item("Undo", "Ctrl+Z")
                    .enabled(b.can_undo())
                    .item("Redo", "Ctrl+Shift+Z")
                    .enabled(b.can_redo())
                    .sep()
                    .item("Copy", "Ctrl+C")
                    .item("Copy total", "Ctrl+Shift+C")
                    .item("Paste", "Ctrl+V")
                    .sep()
                    .item_hint("Clear all", "Esc")
                    .enabled(!b.lines.is_empty() || !b.typing.is_empty() || b.op != Op::Add),
            ],
        );
    }

    fn menu_choices(&mut self, ui: &mut Ui) {
        if ui.menu_item("File/Export CSV...") {
            self.modal = match chooser::choose_save(ui, FILTER, "bill.csv", "") {
                Ok(c) => Modal::Saving(c),
                Err(_) => Modal::Failed(String::from("The file chooser could not be opened.")),
            };
            ui.request_frame();
        }
        let changed = if ui.menu_item("Edit/Undo") {
            self.bill.undo()
        } else if ui.menu_item("Edit/Redo") {
            self.bill.redo()
        } else if ui.menu_item("Edit/Paste") {
            self.paste()
        } else if ui.menu_item("Edit/Clear all") {
            self.bill.clear_all()
        } else {
            false
        };
        if ui.menu_item("Edit/Copy") {
            self.copy(ui);
        }
        if ui.menu_item("Edit/Copy total") {
            sys::clipboard_set(&self.bill.total_text());
        }
        if changed {
            self.changed(ui);
        }
    }

    fn paste(&mut self) -> bool {
        sys::clipboard_text().is_some_and(|t| self.bill.paste(&t))
    }

    fn copy(&mut self, ui: &mut Ui) {
        if sys::clipboard_set(&self.bill.copy_text()) {
            self.copied_at = Some(sys::now_ms());
            ui.request_frame_in(COPIED_MS);
        }
    }

    fn changed(&mut self, ui: &mut Ui) {
        self.follow = true;
        ui.request_frame();
    }

    fn keys(&mut self, ui: &mut Ui) {
        let b = &mut self.bill;
        let mut changed = false;
        if let Some(k) = ui.key_pressed() {
            let plain = k.plain();
            changed = match k.code {
                key::ENTER if plain => b.commit(),
                key::BACKSPACE if plain => b.backspace(),
                key::DELETE if plain => b.delete(),
                key::LEFT if plain => b.move_caret(-1),
                key::RIGHT if plain => b.move_caret(1),
                key::HOME if plain => b.move_caret(i32::MIN),
                key::END if plain => b.move_caret(i32::MAX),
                key::ESC if plain => b.clear_all(),
                key::PASTE => sys::clipboard_text().is_some_and(|t| b.paste(&t)),
                _ => false,
            };
        }
        if let Some(c) = ui.char_typed() {
            changed |= b.type_char(c);
        }
        if changed {
            self.changed(ui);
        }
    }

    /// Height of the bill's content: the lines, the typed one with its message, the rule and the total.
    fn content_h(&self) -> i32 {
        let error = if self.bill.error.is_some() { ROW_H } else { 0 };
        let rows = (self.bill.lines.len() as i32 + 1) * ROW_H;
        ROLL_TOP + rows + error + RULE_GAP + theme::BORDER + TOTAL_GAP + TOTAL_H + ROLL_BOTTOM
    }

    fn roll(&mut self, ui: &mut Ui, r: Rect) {
        ui.canvas().fill(r.x, r.y, r.w, r.h, theme::bg());
        let content_h = self.content_h();
        let follow = core::mem::take(&mut self.follow);
        ui.region(r, |ui| {
            ui.scroll_view(r.h, content_h, ROW_H, |ui, view| {
                if follow {
                    view.scroll_to(content_h);
                }
                self.draw_roll(ui, view);
            });
        });
    }

    fn draw_roll(&self, ui: &mut Ui, view: &mut ScrollView) {
        let v = view.rect;
        let right = v.x + v.w - PAD_X;
        let mut y = ROLL_TOP;
        for line in &self.bill.lines {
            if view.is_visible(y, ROW_H) {
                let value = line.value.money();
                draw_line(ui, v, view.screen_y(y), line.op, &value, theme::fg());
                let room = right - text_width(Font::Body, &value) - GAP - (v.x + EXPR_X);
                let shown = fit_text(Font::Body, &line.expr, room);
                ui.canvas().text(Font::Body, v.x + EXPR_X, view.screen_y(y), &shown, theme::fg());
            }
            y += ROW_H;
        }
        self.draw_typing(ui, v, view.screen_y(y));
        y += ROW_H;
        if let Some(error) = &self.bill.error {
            // a row of its own, as high as a line, the smaller text in its middle
            let ey = view.screen_y(y) + (ROW_H - font_height(Font::Small)) / 2;
            ui.canvas().text(Font::Small, v.x + EXPR_X, ey, error, theme::text_red());
            y += ROW_H;
        }
        y += RULE_GAP;
        let sy = view.screen_y(y);
        let mut x = v.x + PAD_X;
        while x < right {
            ui.canvas().fill(x, sy, DASH.min(right - x), theme::BORDER, theme::line());
            x += DASH + DASH_GAP;
        }
        y += theme::BORDER + TOTAL_GAP;
        let total = self.bill.total.money();
        let ty = view.screen_y(y);
        let tw = text_width(Font::Large, &total);
        let tx = right - tw;
        // the big figure is taller than its line: centred on it, "=" on the same baseline
        let large_y = ty + (TOTAL_H - font_height(Font::Large)) / 2;
        ui.canvas().text(Font::Large, tx, large_y, &total, theme::fg());
        let eq_y = ty + TOTAL_H - font_height(Font::Body) - 3;
        ui.canvas().text(Font::Body, tx - EQUALS_GAP - text_width(Font::Body, "="), eq_y, "=", theme::text2());
    }

    /// The line being typed: on the hover colour, with the caret and, when it can be read, its value in dim.
    fn draw_typing(&self, ui: &mut Ui, v: Rect, sy: i32) {
        let b = &self.bill;
        ui.canvas().fill(v.x, sy, v.w, ROW_H, theme::hover_bg());
        let live = b.live().map(|d| d.money()).unwrap_or_default();
        draw_line(ui, v, sy, b.op, &live, theme::text2());
        let right = v.x + v.w - PAD_X;
        let left = v.x + EXPR_X;
        let room = right - left - if live.is_empty() { 0 } else { text_width(Font::Body, &live) + GAP };
        // a line longer than its room moves left so that the caret stays in sight
        let caret_px = text_width(Font::Body, &b.typing[..b.caret]);
        let shift = (caret_px + 1 + ui::theme::CARET_W - room).max(0);
        let s = ui.canvas();
        s.clip(left, sy, room.max(0), ROW_H);
        s.text(Font::Body, left - shift, sy, &b.typing, theme::fg());
        s.fill(left - shift + caret_px + 1, sy + CARET_Y, theme::CARET_W, CARET_H, theme::fg());
        s.clip_reset();
    }

    fn footer(&mut self, ui: &mut Ui, r: Rect) {
        let s = ui.canvas();
        s.fill(r.x, r.y, r.w, theme::BORDER, theme::line());
        s.fill(r.x, r.y + theme::BORDER, r.w, FOOTER_H, theme::bar_bg());
        let n = self.bill.lines.len();
        let count = if n == 1 { String::from("1 line") } else { format!("{} lines", n) };
        let fy = r.y + theme::BORDER;
        s.text(Font::Small, r.x + PAD_X, fy + (FOOTER_H - font_height(Font::Small)) / 2, &count, theme::text2());
        let copied = self.copied_at.is_some_and(|t| sys::now_ms().wrapping_sub(t) < COPIED_MS);
        if !copied {
            self.copied_at = None;
        }
        let button = Rect { x: r.x + r.w - PAD_X - COPY_W, y: fy + (FOOTER_H - theme::CTRL_H) / 2, w: COPY_W, h: theme::CTRL_H };
        let mut pressed = false;
        ui.region(button, |ui| pressed = ui.button_w(if copied { "Copied" } else { "Copy" }, COPY_W, false, true));
        if pressed {
            self.copy(ui);
        }
    }

    fn dialogs(&mut self, ui: &mut Ui) {
        match core::mem::replace(&mut self.modal, Modal::None) {
            Modal::None => {}
            Modal::Saving(mut c) => match c.poll(ui) {
                None => self.modal = Modal::Saving(c),
                Some(answer) => {
                    ui.request_frame();
                    if let Answer::Chosen(choice) = answer {
                        if let Err(e) = fs::save(choice.path(), self.bill.csv().as_bytes()) {
                            self.modal = Modal::Failed(format!("The file could not be saved: {}", e.message()));
                        }
                    }
                }
            },
            Modal::Failed(message) => {
                if ui.dialog("Export CSV", &message, &["OK"]).is_none() {
                    self.modal = Modal::Failed(message);
                }
            }
        }
    }
}

/// The operator and the value of a line at `sy`; the expression is drawn by the caller.
fn draw_line(ui: &mut Ui, v: Rect, sy: i32, op: Op, value: &str, value_color: Color) {
    let s = ui.canvas();
    s.text(Font::Bold, v.x + PAD_X, sy, op.symbol(), op_color(op));
    let right = v.x + v.w - PAD_X;
    s.text(Font::Body, right - text_width(Font::Body, value), sy, value, value_color);
}

fn run(_args: Vec<String>) {
    let mut app = App::new();
    ui::run("Calculator", WIDTH, HEIGHT, |ui| app.frame(ui));
}

meokit::app!(run);
