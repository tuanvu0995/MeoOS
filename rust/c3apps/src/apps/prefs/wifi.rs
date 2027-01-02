//! Wi-Fi: the switch, whether to ask before joining a new network, and the networks in range with what joins,
//! leaves and forgets them (docs/drivers/wifi.md). The list is re-read on every frame; a join goes on in the system and
//! its result shows here. Design: lara-bridge design/wifi, "System-setting-Wi-Fi".
use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::settings;
use meokit::ui::{self, theme, Rect, Ui};
use meokit::ui_extra::ButtonKind;
use meokit::wifi::{self, Error, Network, Security, State as WifiState};
use alloc::format;
use alloc::string::String;

/// The header of the table: 22 px for its titles, the line under them below that.
const HEADER_H: i32 = 22;
/// A row of the table: a button with 3 px above and below (the design's rows).
const NET_ROW_H: i32 = theme::CTRL_H + 6;
/// The columns from the right: the action, the security, the signal.
const ACTION_W: i32 = 94;
const SECURITY_W: i32 = 74;
const SIGNAL_W: i32 = 56;
const DOT_GAP: i32 = 6;
/// The faint part of a sign of signal, of 255.
const FAINT: u32 = 0x5A;
const DIALOG_W: i32 = 360;
const WINDOW: &str = "System Settings";

#[derive(Default)]
pub struct State {
    /// The network chosen in the table.
    selected: Option<String>,
    /// The dialog that asks for a password: the network's name (empty: "Join other...", which asks for it too).
    form: Option<Form>,
    /// The details of a network are shown.
    details: Option<Network>,
    /// The network last joined from here, to say why it did not work.
    joining: Option<String>,
    looked: bool,
}

struct Form {
    ssid: String,
    other: bool,
    password: String,
    wrong: &'static str,
}

/// The sign for a strength: as many arcs as it is strong.
fn level(rssi: i8) -> &'static str {
    match rssi {
        -55..=0 => "wifi",
        -67..=-56 => "wifi2",
        -78..=-68 => "wifi1",
        _ => "wifidot",
    }
}

fn security_text(s: Security) -> &'static str {
    match s {
        Security::Open => "Open",
        Security::Wpa2 => "WPA2",
        Security::Wpa3 => "WPA3",
        Security::Other => "Other",
    }
}

fn error_text(e: Error) -> &'static str {
    match e {
        Error::None => "",
        Error::NotFound => "The network is not in range",
        Error::Unsupported => "This kind of network cannot be joined yet",
        Error::Password => "Wrong password",
        Error::Timeout => "The network did not answer",
        Error::Refused => "The network refused to let this computer join",
        Error::Adapter => "The Wi-Fi adapter failed",
    }
}

fn text_at(ui: &mut Ui, x: i32, r: Rect, w: i32, text: &str, color: Color) {
    let shown = ui::fit_text(Font::Body, text, w - theme::CELL_PAD);
    ui.canvas().text(Font::Body, x, r.y + (r.h - font_height(Font::Body)) / 2, &shown, color);
}

fn button_width(label: &str) -> i32 {
    text_width(Font::Small, label) + 2 * (theme::BTN_PAD + theme::BORDER)
}

/// Join a network: one that needs a password not yet known asks for it first.
fn join(st: &mut State, n: &Network) {
    if n.security == Security::Wpa2 && !n.known {
        st.form = Some(Form { ssid: n.ssid.clone(), other: false, password: String::new(), wrong: "" });
    } else if wifi::join(&n.ssid, "") {
        st.joining = Some(n.ssid.clone());
    }
}

fn networks_panel(ui: &mut Ui, st: &mut State, status: &wifi::Status, list: &[Network], h: i32) {
    ui.section("Networks", h, |ui| {
        if status.state == WifiState::Off || list.is_empty() {
            let at = ui.place(0, 0);
            let y = at.y + (theme::ROW_H - font_height(Font::Body)) / 2;
            let text = if status.state == WifiState::Off { "Wi-Fi is off" } else { "No networks found" };
            ui.canvas().text(Font::Body, at.x + theme::CELL_PAD, y, text, theme::text2());
            ui.spacer(theme::ROW_H);
            return;
        }
        let width = ui.width_available();
        let action_x = width - ACTION_W;
        let security_x = action_x - SECURITY_W;
        let signal_x = security_x - SIGNAL_W;
        let at = ui.place(0, 0);
        let y = at.y + (HEADER_H - font_height(Font::Body)) / 2;
        let s = ui.canvas();
        for (x, title) in [(theme::CELL_PAD, "Name"), (signal_x, "Signal"), (security_x, "Security")] {
            s.text(Font::Body, at.x + x, y, title, theme::text2());
        }
        s.fill(at.x, at.y + HEADER_H, width, theme::BORDER, theme::line());
        ui.spacer(HEADER_H + theme::BORDER);
        let top = ui.place(0, 0);
        let rows = ((ui.height_available()) / NET_ROW_H).max(1) as usize;
        let shown = list.len().min(rows);
        let first = ui.scroll_rows(Rect { x: top.x, y: top.y, w: width, h: shown as i32 * NET_ROW_H }, NET_ROW_H, list.len());
        for n in list.iter().skip(first).take(shown) {
            let at = ui.place(0, 0);
            let row = Rect { x: at.x, y: at.y, w: width, h: NET_ROW_H };
            let button = Rect { x: row.x + width - theme::CELL_PAD - button_width("Join"), y: row.y + (row.h - theme::CTRL_H) / 2,
                                w: button_width("Join"), h: theme::CTRL_H };
            let joinable = !n.connected && matches!(n.security, Security::Open | Security::Wpa2);
            let joining = status.state == WifiState::Joining && status.ssid == n.ssid;
            if ui.pointer_area(row).pressed {
                st.selected = Some(n.ssid.clone());
            }
            let chosen = st.selected.as_deref() == Some(n.ssid.as_str());
            let active = chosen && ui.is_active();
            if chosen {
                ui.canvas().fill(row.x, row.y, row.w, row.h, if active { theme::accent() } else { theme::line() });
            }
            let ink = if active { theme::on_accent() } else { theme::fg() };
            text_at(ui, row.x + theme::CELL_PAD, row, signal_x - theme::CELL_PAD, &n.ssid, ink);
            let iy = row.y + (row.h - 12) / 2;
            let s = ui.canvas();
            s.icon(12, "wifi", row.x + signal_x, iy, FAINT << 24 | (ink & 0xFF_FFFF));
            s.icon(12, level(n.rssi), row.x + signal_x, iy, ink);
            text_at(ui, row.x + security_x, row, SECURITY_W, security_text(n.security), ink);
            if n.connected {
                let r = theme::SP2;
                let dx = row.x + action_x + theme::CELL_PAD;
                ui.canvas().circle(dx + r, row.y + row.h / 2, r, theme::green());
                text_at(ui, dx + 2 * r + DOT_GAP, row, ACTION_W, "Joined", ink);
            } else if joining {
                text_at(ui, row.x + action_x + theme::CELL_PAD, row, ACTION_W, "Joining...", ink);
            } else if joinable && ui.button_at(button.x, button.y, "Join") {
                st.selected = Some(n.ssid.clone());
                join(st, n);
            }
            ui.spacer(NET_ROW_H);
        }
    });
}

pub fn page(ui: &mut Ui, st: &mut State) {
    let status = wifi::status();
    if status.state == WifiState::None {
        ui.empty_state("No Wi-Fi adapter");
        return;
    }
    if !st.looked {
        st.looked = wifi::scan();
    }
    let list = wifi::networks();
    if st.selected.is_none() {
        st.selected = list.iter().find(|n| n.connected).map(|n| n.ssid.clone());
    }
    let mut on = status.state != WifiState::Off;
    let mut ask = settings::get_bool("wifi.ask", true);
    ui.section("Wi-Fi", Ui::group_height(2), |ui| {
        ui.label_row("Wi-Fi", |ui| {
            ui.push_right(theme::SWITCH_W);
            if ui.toggle("", &mut on) {
                settings::set_bool("wifi.on", on);
            }
        });
        ui.label_row("Ask before joining new networks", |ui| {
            ui.push_right(theme::SWITCH_W);
            if ui.toggle("", &mut ask) {
                settings::set_bool("wifi.ask", ask);
            }
        });
    });
    // the table takes what the footer leaves, with a gap above it as between the panels
    let h = ui.height_available() - theme::CTRL_H - theme::ROW_GAP - 2 * theme::GAP;
    networks_panel(ui, st, &status, &list, h);
    let chosen = st.selected.as_ref().and_then(|s| list.iter().find(|n| &n.ssid == s)).cloned();
    let error = match &st.joining {
        Some(s) if status.state == WifiState::Idle && &status.ssid == s => error_text(status.error),
        _ => "",
    };
    let buttons = [
        ("Forget", ButtonKind::Normal, chosen.as_ref().is_some_and(|n| n.known || n.connected)),
        ("Join other...", ButtonKind::Normal, on),
        ("Details", ButtonKind::Normal, chosen.is_some()),
    ];
    match ui.footer_row(error, &buttons) {
        Some(0) => {
            if let Some(n) = &chosen {
                wifi::forget(&n.ssid);
            }
        }
        Some(1) => st.form = Some(Form { ssid: String::new(), other: true, password: String::new(), wrong: "" }),
        Some(2) => st.details = chosen,
        _ => {}
    }
}

/// The dialogs of the page: the password of a network, and the details of one. Call it in every frame, after
/// the page layout.
pub fn overlay(ui: &mut Ui, st: &mut State) {
    if let Some(n) = st.details.take() {
        let text = format!("Signal {} dBm, channel {}, {}{}", n.rssi, n.channel, security_text(n.security),
                           if n.known { ", password remembered" } else { "" });
        if ui.dialog(&n.ssid, &text, &["OK"]).is_none() {
            st.details = Some(n);
        }
        return;
    }
    let Some(mut form) = st.form.take() else {
        return;
    };
    let rows = 1 + form.other as i32;
    let message = if form.wrong.is_empty() { 0 } else { 18 + theme::ROW_GAP };
    let height = rows * (theme::ROW_H + theme::ROW_GAP) + message;
    let title = if form.other { String::from("Join a network") } else { format!("Join {}", form.ssid) };
    let mut entered = false;
    let pressed = ui.form_window(WINDOW, &title, DIALOG_W, height, &["Cancel", "Join"], false, |ui| {
        if form.other {
            ui.label_row("Name", |ui| {
                entered |= ui.text_input(&mut form.ssid).1;
            });
        }
        ui.label_row("Password", |ui| {
            if !form.wrong.is_empty() {
                ui.mark_error();
            }
            entered |= ui.password_input(&mut form.password).1;
        });
        if !form.wrong.is_empty() {
            let r = ui.place(ui.width_available(), 18);
            let y = r.y + (r.h - font_height(Font::Small)) / 2;
            ui.canvas().text(Font::Small, r.x + r.w - text_width(Font::Small, form.wrong), y, form.wrong, theme::text_red());
        }
    });
    let done = match pressed {
        Some(0) => true,
        Some(1) => false,
        _ if entered => false,
        _ => {
            st.form = Some(form);
            return;
        }
    };
    if !done {
        let password_ok = form.password.is_empty() || (8..=63).contains(&form.password.len());
        form.wrong = if form.ssid.is_empty() || form.ssid.len() > 32 {
            "Type the network's name"
        } else if !password_ok {
            "A password has 8 to 63 characters"
        } else if !wifi::join(&form.ssid, &form.password) {
            "Wi-Fi is off or has no adapter"
        } else {
            ""
        };
        if !form.wrong.is_empty() {
            st.form = Some(form);
            ui.request_frame();
            return;
        }
        st.joining = Some(form.ssid.clone());
        st.selected = Some(form.ssid.clone());
    }
    ui.password_wipe(&mut form.password);
    ui.request_frame();
}

