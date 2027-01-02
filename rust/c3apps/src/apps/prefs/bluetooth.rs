//! Bluetooth: the switch, the paired devices with what each is doing, and the devices nearby that can be paired
//! (docs/drivers/bluetooth.md). Every button acts at once; a passkey to type shows in a small window of its own.
//! Design: bluetooth/Bluetooth, light@1x.png; the passkey: wifi/Wi-Fi and Bluetooth in the bar, light@1x.png.
use meokit::bt::{self, Adapter, Device, Link, Target};
use meokit::fs;
use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::sys;
use meokit::ui::{self, theme, Rect, Ui};
use meokit::ui_extra::ButtonKind;
use alloc::format;
use alloc::string::String;

/// A row of the tables: each holds a button.
const ROW_H: i32 = theme::ACTION_ROW_H;
/// Where the Type and Status columns start, from the left of the table.
const TYPE_X: i32 = 155;
const STATUS_X: i32 = 243;
const DOT_GAP: i32 = 6;
/// The passkey window: its width; in its body the number's band, the line under it and the space left.
const DIALOG_W: i32 = 360;
const PASSKEY_H: i32 = 38;
const BODY_FOOT: i32 = 10;
const WINDOW: &str = "Bluetooth";
/// How often the devices nearby are asked for while the page shows them; the service looks for a few
/// seconds after each time.
const SCAN_EVERY_MS: u32 = 1000;
const HOSTNAME_FILE: &str = "/etc/hostname";

#[derive(Default)]
pub struct State {
    /// The paired device chosen, for "Forget device".
    selected: Option<Target>,
    scanned: u32,
    error: &'static str,
}

impl State {
    /// The page is not shown: stop asking for devices nearby.
    pub fn leave(&mut self) {
        self.scanned = 0;
    }
}

/// The page shows only on a machine with an adapter.
pub fn present() -> bool {
    bt::status().is_some_and(|s| s.adapter != Adapter::None)
}

fn text_at(ui: &mut Ui, x: i32, r: Rect, w: i32, text: &str, color: Color) {
    let shown = ui::fit_text(Font::Body, text, w - theme::CELL_PAD);
    ui.canvas().text(Font::Body, x, r.y + (r.h - font_height(Font::Body)) / 2, &shown, color);
}

fn header(ui: &mut Ui, columns: &[(i32, &str)]) {
    let at = ui.place(0, 0);
    let width = ui.width_available();
    let y = at.y + (theme::HEAD_H - font_height(Font::Body)) / 2;
    let s = ui.canvas();
    for (x, title) in columns {
        s.text(Font::Body, at.x + x, y, title, theme::text2());
    }
    s.fill(at.x, at.y + theme::HEAD_H, width, theme::BORDER, theme::line());
    ui.spacer(theme::HEAD_H + theme::BORDER);
}

fn note(ui: &mut Ui, text: &str) {
    let at = ui.place(0, 0);
    let y = at.y + (theme::ROW_H - font_height(Font::Body)) / 2;
    ui.canvas().text(Font::Body, at.x + theme::CELL_PAD, y, text, theme::text2());
    ui.spacer(theme::ROW_H);
}

/// A button at the right end of a row, `CELL_PAD` from it
fn row_button(ui: &mut Ui, row: Rect, label: &str, enabled: bool) -> bool {
    let w = ui.button_width(label);
    let r = Rect { x: row.x + row.w - theme::CELL_PAD - w, y: row.y + (row.h - theme::CTRL_H) / 2, w, h: theme::CTRL_H };
    let mut pressed = false;
    ui.region(r, |ui| pressed = ui.button_enabled(label, enabled));
    pressed
}

fn table_height(rows: usize) -> i32 {
    let table = if rows == 0 { theme::ROW_H } else { theme::HEAD_H + theme::BORDER + rows as i32 * ROW_H };
    Ui::group_height(1) - theme::ROW_H + table
}

fn link_text(link: Link) -> (Color, &'static str) {
    match link {
        Link::Connected => (theme::green(), "Connected"),
        Link::Connecting => (theme::yellow(), "Connecting..."),
        Link::Unreachable => (theme::red(), "Not reachable"),
        Link::Idle => (theme::fg(), "Not connected"),
    }
}

fn paired_panel(ui: &mut Ui, st: &mut State, devices: &[Device]) {
    ui.section("My devices", table_height(devices.len()), |ui| {
        if devices.is_empty() {
            note(ui, "No devices paired");
            return;
        }
        header(ui, &[(theme::CELL_PAD, "Name"), (TYPE_X, "Type"), (STATUS_X, "Status")]);
        let width = ui.width_available();
        for d in devices {
            let at = ui.place(0, 0);
            let row = Rect { x: at.x, y: at.y, w: width, h: ROW_H };
            let chosen = st.selected == Some(d.id);
            // grey while the window is not the active one, as under the passkey window
            let active = chosen && ui.is_active();
            if chosen {
                ui.canvas().fill(row.x, row.y, row.w, row.h, if active { theme::accent() } else { theme::line() });
            }
            let ink = if active { theme::on_accent() } else { theme::fg() };
            let busy = matches!(d.link, Link::Connected | Link::Connecting);
            let label = if busy { "Disconnect" } else { "Connect" };
            let button = ui.button_width(label) + theme::CELL_PAD;
            if row_button(ui, row, label, true) {
                if busy { bt::disconnect(&d.id) } else { bt::connect(&d.id) };
                ui.request_frame();
            } else if ui.pointer_area(Rect { w: width - button, ..row }).pressed {
                st.selected = Some(d.id);
                ui.request_frame();
            }
            text_at(ui, row.x + theme::CELL_PAD, row, TYPE_X - theme::CELL_PAD, &d.name, ink);
            text_at(ui, row.x + TYPE_X, row, STATUS_X - TYPE_X, d.kind.label(), ink);
            let (dot, status) = link_text(d.link);
            let radius = theme::SP2;
            let dot = if active { ink } else { dot };
            ui.canvas().circle(row.x + STATUS_X + radius, row.y + row.h / 2, radius, dot);
            let sx = STATUS_X + 2 * radius + DOT_GAP;
            text_at(ui, row.x + sx, row, width - button - sx, status, ink);
            ui.spacer(ROW_H);
        }
    });
}

fn nearby_panel(ui: &mut Ui, devices: &[Device], pairing: bool) {
    ui.section("Nearby", table_height(devices.len()), |ui| {
        if devices.is_empty() {
            note(ui, "Looking for devices...");
            return;
        }
        header(ui, &[(theme::CELL_PAD, "Name"), (TYPE_X, "Type")]);
        let width = ui.width_available();
        for d in devices {
            let at = ui.place(0, 0);
            let row = Rect { x: at.x, y: at.y, w: width, h: ROW_H };
            if row_button(ui, row, "Pair", !pairing) {
                bt::pair(&d.id);
                ui.request_frame();
            }
            text_at(ui, row.x + theme::CELL_PAD, row, TYPE_X - theme::CELL_PAD, &d.name, theme::fg());
            text_at(ui, row.x + TYPE_X, row, STATUS_X - TYPE_X, d.kind.label(), theme::fg());
            ui.spacer(ROW_H);
        }
    });
}

pub fn page(ui: &mut Ui, st: &mut State) {
    let Some(s) = bt::status() else {
        ui.empty_state("Bluetooth cannot be read");
        return;
    };
    if s.adapter == Adapter::None {
        ui.empty_state("No Bluetooth adapter");
        return;
    }
    let mut on = s.adapter != Adapter::Off;
    ui.section("Bluetooth", Ui::group_height(2), |ui| {
        ui.label_row("Bluetooth", |ui| {
            ui.push_right(theme::SWITCH_W);
            if ui.toggle("", &mut on) {
                bt::set_on(on);
                ui.request_frame();
            }
        });
        let name = fs::read_to_string(HOSTNAME_FILE).map(|t| String::from(t.trim())).unwrap_or_default();
        ui.value_row("Visible as", &name);
    });
    // what the devices are doing changes without input
    ui.request_frame_in(500);
    match s.adapter {
        Adapter::On => {}
        Adapter::Off => return,
        Adapter::Starting => return ui.empty_state("Starting..."),
        _ => return ui.empty_state("The adapter does not answer"),
    }
    let now = sys::now_ms();
    if st.scanned == 0 || now.wrapping_sub(st.scanned) >= SCAN_EVERY_MS {
        bt::scan();
        st.scanned = now.max(1);
    }
    if st.selected.is_some_and(|t| !s.paired.iter().any(|d| d.id == t)) {
        st.selected = None;
    }
    paired_panel(ui, st, &s.paired);
    nearby_panel(ui, &s.nearby, s.pairing.is_some());
    let chosen = st.selected;
    if ui.footer_row(st.error, &[("Forget device", ButtonKind::Normal, chosen.is_some())]) == Some(0) {
        if let Some(t) = chosen {
            st.error = if bt::forget(&t) { "" } else { "The device was not forgotten" };
            st.selected = None;
        }
        ui.request_frame();
    }
}

/// The passkey to type on the device being paired, in a window of its own while it is shown.
pub fn overlay(ui: &mut Ui, _st: &mut State) {
    let Some((who, Some(passkey))) = bt::status().and_then(|s| s.pairing) else { return };
    let number = format!("{:03} {:03}", passkey / 1000, passkey % 1000);
    let body_h = PASSKEY_H + theme::CTRL_H + BODY_FOOT;
    let title = format!("Pair with {}", who.name);
    let pressed = ui.form_window(WINDOW, &title, DIALOG_W, body_h, &["Cancel"], false, |ui| {
        let w = ui.width_available();
        let r = ui.place(w, PASSKEY_H);
        let nw = text_width(Font::Large, &number);
        ui.canvas().text(Font::Large, r.x + (r.w - nw) / 2, r.y + (r.h - font_height(Font::Large)) / 2, &number, theme::fg());
        let r = ui.place(w, theme::CTRL_H);
        let line = "Type it on the keyboard, then Enter.";
        ui.canvas().text(Font::Body, r.x, r.y + (r.h - font_height(Font::Body)) / 2, line, theme::fg());
    });
    if pressed == Some(0) {
        bt::cancel();
    }
}
