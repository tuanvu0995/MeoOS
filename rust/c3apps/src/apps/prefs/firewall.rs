//! Firewall: the switch, the rules in the order they are tried, and what services and apps have opened
//! (docs/network/firewall.md). The switch and the rules are a draft that Apply saves, with an administrator's consent;
//! taking an app's port back takes effect at once. Design: firewall-light.png, firewall-dark.png.
use crate::pkg;
use meokit::appicon;
use meokit::firewall::{self, OpenPort, Rule, Source, View};
use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::sys;
use meokit::ui::{self, theme, Rect, Ui};
use meokit::ui_extra::ButtonKind;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

/// Rows a table shows before it scrolls inside its panel.
const ROWS: usize = 4;
/// The header of a table in a panel: 22 px for its titles, the line under them below that; and between two
/// columns this much.
const HEADER_H: i32 = 22;
const COLUMN_GAP: i32 = 8;
const DOT_GAP: i32 = 6;
/// The buttons under the rules: the space above their row and the row's height.
const BAR_LEAD: i32 = 4;
const BAR_H: i32 = 24;
/// The line that says what is wrong, under its field.
const MESSAGE_H: i32 = 18;
const ACTION_W: i32 = 72;
const PORT_W: i32 = 72;
const PROTO_W: i32 = 72;
const OPEN_PORT_W: i32 = 40;
const FROM_W: i32 = 112;
const REVOKE_W: i32 = 64;
const DIALOG_W: i32 = 360;
const WINDOW: &str = "System Settings";
const SOURCES: [&str; 3] = ["Anywhere", "Local network", "Address"];
const ACTIONS: [&str; 2] = ["Allow", "Deny"];
const PROTOS: [&str; 3] = ["TCP", "UDP", "Any"];

/// The services of the system that open a port, as the page names them.
fn service_label(name: &str) -> Option<&'static str> {
    match name {
        "sshd" => Some("SSH server"),
        "sharing" => Some("Folder sharing"),
        "httpd" => Some("Web server"),
        _ => None,
    }
}

/// What the "Add rule" dialog holds.
struct Form {
    action: usize,
    from: usize,
    address: String,
    port: String,
    proto: usize,
    wrong: &'static str,
    /// Frames in which the field to type in takes the focus (it opens, changes or is wrong).
    focus: u8,
}

#[derive(Default)]
pub struct State {
    /// The switch and the rules as the user has them, once they differ from what is saved.
    draft: Option<(bool, Vec<Rule>)>,
    selected: Option<usize>,
    form: Option<Form>,
    error: &'static str,
}

fn proto_text(p: u8) -> &'static str {
    match p {
        6 => "TCP",
        17 => "UDP",
        _ => "Any",
    }
}

fn address_text(a: u32, bits: u8) -> String {
    let ip = format!("{}.{}.{}.{}", a >> 24, a >> 16 & 255, a >> 8 & 255, a & 255);
    if bits == 32 {
        ip
    } else {
        format!("{}/{}", ip, bits)
    }
}

fn from_text(f: &Source) -> String {
    match f {
        Source::Anywhere => SOURCES[0].to_string(),
        Source::Local => SOURCES[1].to_string(),
        Source::Address(a, bits) => address_text(*a, *bits),
    }
}

/// "a.b.c.d" or "a.b.c.d/bits".
fn parse_address(s: &str) -> Option<(u32, u8)> {
    let (ip, bits) = match s.split_once('/') {
        Some((ip, bits)) => (ip, bits.parse::<u8>().ok().filter(|b| *b <= 32)?),
        None => (s, 32),
    };
    let mut address = 0u32;
    let mut parts = 0;
    for p in ip.split('.') {
        if p.is_empty() || !p.bytes().all(|b| b.is_ascii_digit()) {
            return None;
        }
        address = address << 8 | p.parse::<u8>().ok()? as u32;
        parts += 1;
    }
    (parts == 4).then(|| (if bits == 0 { 0 } else { address & u32::MAX << (32 - bits) }, bits))
}

/// The rule the dialog describes, or what is wrong with it.
fn rule_of(f: &Form) -> Result<Rule, &'static str> {
    let from = match f.from {
        0 => Source::Anywhere,
        1 => Source::Local,
        _ => {
            let (a, bits) = parse_address(f.address.trim()).ok_or("Invalid address")?;
            Source::Address(a, bits)
        }
    };
    let mut proto = [6, 17, 0][f.proto.min(2)];
    let (mut port, mut name) = (0u16, String::new());
    let text = firewall::service_alias(f.port.trim());
    let text = text.as_str();
    match text {
        "" => {}
        _ if text.bytes().all(|b| b.is_ascii_digit()) => port = text.parse().ok().filter(|p| *p > 0).ok_or("Invalid port")?,
        _ if service_label(text).is_some() || pkg::info(text).is_some_and(|i| !i.name.is_empty()) => name.push_str(text),
        _ => return Err("Unknown service"),
    }
    if !name.is_empty() {
        proto = 0; // a service has its own protocol
    }
    Ok(Rule { allow: f.action == 0, from, port, name, proto })
}

fn text_at(ui: &mut Ui, x: i32, r: Rect, w: i32, text: &str, color: Color) {
    let shown = ui::fit_text(Font::Body, text, w - theme::CELL_PAD);
    ui.canvas().text(Font::Body, x, r.y + (r.h - font_height(Font::Body)) / 2, &shown, color);
}

/// The column titles of a table in a panel, and the line under them.
fn header(ui: &mut Ui, columns: &[(i32, &str)]) {
    let at = ui.place(0, 0);
    let width = ui.width_available();
    let y = at.y + (HEADER_H - font_height(Font::Body)) / 2;
    let s = ui.canvas();
    for (x, title) in columns {
        s.text(Font::Body, at.x + x, y, title, theme::text2());
    }
    s.fill(at.x, at.y + HEADER_H, width, theme::BORDER, theme::line());
    ui.spacer(HEADER_H + theme::BORDER);
}

fn button_width(label: &str) -> i32 {
    text_width(Font::Small, label) + 2 * (theme::BTN_PAD + theme::BORDER)
}

fn empty_panel(ui: &mut Ui, text: &str) {
    let at = ui.place(0, 0);
    let y = at.y + (theme::ROW_H - font_height(Font::Body)) / 2;
    ui.canvas().text(Font::Body, at.x + theme::CELL_PAD, y, text, theme::text2());
    ui.spacer(theme::ROW_H);
}

fn rules_panel(ui: &mut Ui, st: &mut State, rules: &mut Vec<Rule>) {
    let shown = rules.len().min(ROWS) as i32;
    let table_h = if rules.is_empty() { theme::ROW_H } else { HEADER_H + theme::BORDER + shown * theme::ROW_H };
    let h = Ui::group_height(1) - theme::ROW_H + table_h + BAR_LEAD + BAR_H;
    ui.section("Rules", h, |ui| {
        if rules.is_empty() {
            empty_panel(ui, "No rules");
        } else {
            let width = ui.width_available();
            let proto_x = width - PROTO_W - COLUMN_GAP;
            let port_x = proto_x - PORT_W - COLUMN_GAP;
            let from_x = theme::CELL_PAD + ACTION_W + COLUMN_GAP;
            header(ui, &[(theme::CELL_PAD, "Action"), (from_x, "From"), (port_x, "Port"), (proto_x, "Protocol")]);
            let top = ui.place(0, 0);
            let first = ui.scroll_rows(Rect { x: top.x, y: top.y, w: width, h: shown * theme::ROW_H }, theme::ROW_H, rules.len());
            for (i, r) in rules.iter().enumerate().skip(first).take(shown as usize) {
                let at = ui.place(0, 0);
                let row = Rect { x: at.x, y: at.y, w: width, h: theme::ROW_H };
                if ui.pointer_area(row).pressed {
                    st.selected = Some(i);
                }
                let chosen = st.selected == Some(i);
                // grey while the window is not the active one, as under the "Add rule" dialog
                let active = chosen && ui.is_active();
                if chosen {
                    ui.canvas().fill(row.x, row.y, row.w, row.h, if active { theme::accent() } else { theme::line() });
                }
                let ink = if active { theme::on_accent() } else { theme::fg() };
                let dot = if r.allow { theme::green() } else { theme::red() };
                let radius = theme::SP2;
                ui.canvas().circle(row.x + theme::CELL_PAD + radius, row.y + row.h / 2, radius, dot);
                let verb_x = row.x + theme::CELL_PAD + 2 * radius + DOT_GAP;
                text_at(ui, verb_x, row, ACTION_W, ACTIONS[!r.allow as usize], ink);
                text_at(ui, row.x + from_x, row, port_x - from_x, &from_text(&r.from), ink);
                let port = match (r.name.as_str(), r.port) {
                    ("", 0) => String::from("Any"),
                    ("", p) => p.to_string(),
                    (name, _) => String::from(name),
                };
                text_at(ui, row.x + port_x, row, PORT_W, &port, ink);
                // the services speak TCP; an app's rule covers whatever it opened
                let proto = if service_label(&r.name).is_some() { "TCP" } else { proto_text(r.proto) };
                text_at(ui, row.x + proto_x, row, PROTO_W, proto, ink);
                ui.spacer(theme::ROW_H);
            }
        }
        ui.spacer(BAR_LEAD);
        let chosen = st.selected.filter(|i| *i < rules.len());
        // an icon button is 2 px wider than a control is high
        let total = button_width("Remove") + button_width("Add...") + 2 * (theme::CTRL_H + 2) + 3 * theme::ROW_GAP;
        let at = ui.place(0, 0);
        let width = ui.width_available();
        let bar = Rect { x: at.x + width - total, y: at.y + (BAR_H - theme::CTRL_H) / 2, w: total, h: theme::CTRL_H };
        ui.region(bar, |ui| {
            ui.row(|ui| {
                if ui.button_enabled("Remove", chosen.is_some()) {
                    if let Some(i) = chosen {
                        rules.remove(i);
                        st.selected = None;
                    }
                }
                // the first rule that matches wins, so the order is part of the rules
                if ui.icon_button(ui::Icon::Up, chosen.is_some_and(|i| i > 0)) {
                    if let Some(i) = chosen {
                        rules.swap(i, i - 1);
                        st.selected = Some(i - 1);
                    }
                }
                if ui.icon_button(ui::Icon::Down, chosen.is_some_and(|i| i + 1 < rules.len())) {
                    if let Some(i) = chosen {
                        rules.swap(i, i + 1);
                        st.selected = Some(i + 1);
                    }
                }
                if ui.button_enabled("Add...", rules.len() < firewall::MAX) {
                    st.form = Some(Form { action: 0, from: 1, address: String::new(), port: String::new(), proto: 0, wrong: "", focus: 2 });
                }
            });
        });
        ui.spacer(BAR_H);
    });
}

fn ports_panel(ui: &mut Ui, st: &mut State, ports: &[OpenPort]) {
    let shown = ports.len().min(ROWS) as i32;
    let table_h = if ports.is_empty() { theme::ROW_H } else { HEADER_H + theme::BORDER + shown * theme::ROW_H };
    ui.section("Open ports", Ui::group_height(1) - theme::ROW_H + table_h, |ui| {
        if ports.is_empty() {
            empty_panel(ui, "No open ports");
            return;
        }
        let width = ui.width_available();
        let revoke_x = width - REVOKE_W - theme::CELL_PAD;
        let from_x = revoke_x - COLUMN_GAP - FROM_W;
        let proto_x = from_x - OPEN_PORT_W - COLUMN_GAP;
        let port_x = proto_x - OPEN_PORT_W - COLUMN_GAP;
        header(ui, &[(theme::CELL_PAD, "Opened by"), (port_x, "Port"), (from_x, "From")]);
        let top = ui.place(0, 0);
        let first = ui.scroll_rows(Rect { x: top.x, y: top.y, w: width, h: shown * theme::ROW_H }, theme::ROW_H, ports.len());
        for p in ports.iter().skip(first).take(shown as usize) {
            let at = ui.place(0, 0);
            let row = Rect { x: at.x, y: at.y, w: width, h: theme::ROW_H };
            let icon_x = row.x + theme::CELL_PAD;
            let text_x = icon_x + theme::APP_ICON_S + theme::CELL_PAD;
            let name = if p.app {
                let y = row.y + (row.h - theme::APP_ICON_S) / 2;
                let name = pkg::info(&p.name).map(|i| i.name).unwrap_or_else(|| p.name.clone());
                appicon::draw(ui.canvas(), icon_x, y, theme::APP_ICON_S, pkg::icon(&p.name).as_deref(), &p.name, &name);
                name
            } else {
                let y = row.y + (row.h - theme::APP_ICON_S) / 2;
                ui.canvas().fill(icon_x, y, theme::APP_ICON_S, theme::APP_ICON_S, theme::teal());
                ui.canvas().icon(10, "gear", icon_x + (theme::APP_ICON_S - 10) / 2, y + (theme::APP_ICON_S - 10) / 2, theme::on_accent());
                String::from(service_label(&p.name).unwrap_or(&p.name))
            };
            text_at(ui, text_x, row, row.x + port_x - text_x, &name, theme::fg());
            text_at(ui, row.x + port_x, row, OPEN_PORT_W, &p.port.to_string(), theme::fg());
            text_at(ui, row.x + proto_x, row, OPEN_PORT_W, proto_text(p.proto), theme::fg());
            text_at(ui, row.x + from_x, row, FROM_W, SOURCES[!p.any_source as usize], theme::fg());
            if p.app && ui.button_at(row.x + revoke_x, row.y + (row.h - theme::CTRL_H) / 2, "Revoke") {
                st.error = if firewall::revoke(&p.name) { "" } else { "The port was not taken back" };
                ui.request_frame();
            }
            ui.spacer(theme::ROW_H);
        }
    });
}

pub fn page(ui: &mut Ui, st: &mut State) {
    let Some(View { enabled, rules, dropped, ports }) = firewall::view() else {
        ui.empty_state("The firewall cannot be read");
        return;
    };
    let (mut on, mut draft) = st.draft.clone().unwrap_or_else(|| (enabled, rules.clone()));
    let mut ports = ports;
    ports.sort_by_key(|p| (p.app, p.port));
    ui.section("Firewall", Ui::group_height(2), |ui| {
        ui.label_row("Firewall", |ui| {
            ui.push_right(theme::SWITCH_W);
            ui.toggle("", &mut on);
        });
        ui.value_row("Blocked packets", &dropped.to_string());
    });
    rules_panel(ui, st, &mut draft);
    ports_panel(ui, st, &ports);
    let changed = on != enabled || draft != rules;
    st.draft = changed.then(|| (on, draft));
    match ui.footer_row(st.error, &[("Revert", ButtonKind::Normal, changed), ("Apply", ButtonKind::Primary, changed)]) {
        Some(0) => {
            st.draft = None;
            st.selected = None;
            st.error = "";
            ui.request_frame();
        }
        Some(1) => {
            if sys::admin_request("firewall", "rules") == sys::AdminAnswer::Granted {
                if let Some((on, draft)) = &st.draft {
                    if firewall::apply(*on, draft) {
                        st.draft = None;
                        st.error = "";
                    } else {
                        st.error = "The rules were not saved";
                    }
                }
            }
            ui.request_frame();
        }
        _ => {}
    }
}

/// What is wrong, under its field, at the right.
fn message_line(ui: &mut Ui, text: &str) {
    let r = ui.place(ui.width_available(), MESSAGE_H);
    let y = r.y + (r.h - font_height(Font::Small)) / 2;
    ui.canvas().text(Font::Small, r.x + r.w - text_width(Font::Small, text), y, text, theme::text_red());
}

/// The "Add rule" dialog, a window of its own; call it in every frame while it is open, after the page layout.
pub fn overlay(ui: &mut Ui, st: &mut State) {
    let Some(mut form) = st.form.take() else {
        return;
    };
    let with_address = form.from == 2;
    let rows = 4 + with_address as i32;
    let message = if form.wrong.is_empty() { 0 } else { MESSAGE_H + theme::ROW_GAP };
    let height = rows * (theme::ROW_H + theme::ROW_GAP) + message;
    let mut entered = false;
    let from_before = form.from;
    let pressed = ui.form_window(WINDOW, "Add rule", DIALOG_W, height, &["Cancel", "Add"], false, |ui| {
        ui.segmented_row("Action", &ACTIONS, &mut form.action);
        ui.label_row("From", |ui| {
            ui.dropdown(&SOURCES, &mut form.from);
        });
        let address_wrong = form.wrong == "Invalid address";
        let port_wrong = !form.wrong.is_empty() && !address_wrong;
        if with_address {
            ui.label_row("Address", |ui| {
                if address_wrong {
                    ui.mark_error();
                }
                if form.focus > 0 && !port_wrong {
                    ui.focus_next();
                }
                entered |= ui.text_input(&mut form.address).1;
            });
            if address_wrong {
                message_line(ui, form.wrong);
            }
        }
        ui.label_row("Port or service", |ui| {
            if port_wrong {
                ui.mark_error();
            }
            if form.focus > 0 && (port_wrong || !with_address) {
                ui.focus_next();
            }
            entered |= ui.text_input(&mut form.port).1;
        });
        if port_wrong {
            message_line(ui, form.wrong);
        }
        ui.segmented_row("Protocol", &PROTOS, &mut form.proto);
    });
    if form.focus > 0 {
        form.focus -= 1;
        ui.request_frame();
    }
    if form.from != from_before && form.from == 2 {
        form.focus = 2;
        ui.request_frame();
    }
    if pressed == Some(0) {
        ui.request_frame();
        return;
    }
    if pressed == Some(1) || (entered && pressed.is_none()) {
        match rule_of(&form) {
            Ok(rule) => {
                let saved = firewall::view();
                let (on, mut rules) = st.draft.take().or_else(|| saved.map(|v| (v.enabled, v.rules))).unwrap_or((true, Vec::new()));
                rules.push(rule);
                st.selected = Some(rules.len() - 1);
                st.draft = Some((on, rules));
                ui.request_frame();
                return;
            }
            Err(wrong) => {
                form.wrong = wrong;
                form.focus = 2;
                ui.request_frame();
            }
        }
    }
    st.form = Some(form);
}
