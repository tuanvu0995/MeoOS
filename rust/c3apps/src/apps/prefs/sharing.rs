//! Sharing: the one place that shows every shared folder (docs/network/sharing.md). The switch, the address, each
//! folder's access and password, and who used them lately. Design: share-settings-light.png,
//! share-settings-dark.png.

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::share::{self, Share, View};
use meokit::ui::{self, theme, ListItem, Rect, Ui};
use meokit::{fs, net, sandbox, sys};

use super::super::sharedialog::{password_field, Dialog};

const WINDOW: &str = "System Settings";
const DIALOG_W: i32 = 360;
const HEADER_H: i32 = 22;
const ACCESS_W: i32 = 128;
const CONNECTED_W: i32 = 96;
const FOLDER_W: i32 = 144;
const BAR_LEAD: i32 = 4;
const BAR_H: i32 = 24;
const EMPTY_H: i32 = 88;
const CHOOSER_H: i32 = 144;
/// A visitor this recent counts as connected: the server reports an address about once a minute.
const CONNECTED_S: u32 = 120;
const ACCESS: [&str; 2] = ["Read only", "Read and write"];

enum Ask {
    /// Stop sharing this folder?
    Stop(String),
    /// A new password for this folder.
    Password(String, String),
    /// Which folder of the home to share: the folders, and the one chosen.
    Add(Vec<String>, Option<usize>),
}

#[derive(Default)]
pub struct State {
    /// The path of the folder whose panel is shown.
    selected: String,
    ask: Option<Ask>,
    /// The "Share" dialog, after a folder was chosen.
    dialog: Option<Dialog>,
    error: &'static str,
}

/// Nobody is connected while sharing is off, whenever the last visit was.
fn connected(view: &View, name: &str) -> usize {
    if !view.on {
        return 0;
    }
    view.visitors.iter().filter(|v| v.name == name && v.seconds_ago < CONNECTED_S).count()
}

/// How long ago a visit was; "now" only while sharing is on.
fn ago(seconds: u32, on: bool) -> String {
    match seconds {
        0..=89 if on => String::from("now"),
        0..=89 => String::from("1 min ago"),
        90..=5399 => format!("{} min ago", (seconds + 30) / 60),
        _ => format!("{} h ago", (seconds + 1800) / 3600),
    }
}

fn text_at(ui: &mut Ui, x: i32, r: Rect, w: i32, text: &str, color: Color) {
    let shown = ui::fit_text(Font::Body, text, w);
    ui.canvas().text(Font::Body, x, r.y + (r.h - font_height(Font::Body)) / 2, &shown, color);
}

fn row(ui: &mut Ui) -> Rect {
    let at = ui.place(0, 0);
    Rect { x: at.x, y: at.y, w: ui.width_available(), h: theme::ROW_H }
}

/// A button at the right end of its own row.
fn right_button(ui: &mut Ui, label: &str, enabled: bool) -> bool {
    let w = text_width(Font::Small, label) + 2 * (theme::BTN_PAD + theme::BORDER);
    let r = row(ui);
    let mut pressed = false;
    ui.region(Rect { x: r.x + r.w - w, y: r.y + (BAR_H - theme::CTRL_H) / 2, w, h: theme::CTRL_H }, |ui| {
        ui.row(|ui| pressed = ui.button_enabled(label, enabled));
    });
    ui.spacer(BAR_H);
    pressed
}

fn switch_panel(ui: &mut Ui, st: &mut State, view: &View) {
    let address = if view.on { share::address(view.port) } else { None };
    ui.section("File sharing", Ui::group_height(1 + address.is_some() as i32), |ui| {
        let mut on = view.on;
        ui.label_row("Share folders on this network", |ui| {
            ui.push_right(theme::SWITCH_W);
            if ui.toggle_enabled("", &mut on, !view.shares.is_empty()) {
                st.error = share::enable(on).err().map(|e| e.message()).unwrap_or("");
                ui.request_frame();
            }
        });
        if let Some(a) = &address {
            let r = row(ui);
            let button = text_width(Font::Small, "Copy") + 2 * (theme::BTN_PAD + theme::BORDER);
            text_at(ui, r.x, r, r.w / 2, "Address", theme::fg());
            let x = r.x + r.w - button - theme::ROW_GAP - text_width(Font::Body, a);
            text_at(ui, x, r, text_width(Font::Body, a) + theme::CELL_PAD, a, theme::text2());
            if ui.button_at(r.x + r.w - button, r.y + (r.h - theme::CTRL_H) / 2, "Copy") {
                sys::clipboard_set(a);
            }
            ui.spacer(theme::ROW_H);
        }
    });
}

fn folder_tile(ui: &mut Ui, x: i32, r: Rect) {
    let y = r.y + (r.h - theme::APP_ICON_S) / 2;
    ui.canvas().fill(x, y, theme::APP_ICON_S, theme::APP_ICON_S, theme::yellow());
    let inset = (theme::APP_ICON_S - 10) / 2;
    ui.canvas().icon10("files", x + inset, y + inset, theme::on_accent());
}

fn folders_panel(ui: &mut Ui, st: &mut State, view: &View) {
    let empty = view.shares.is_empty();
    let table_h = if empty { EMPTY_H } else { HEADER_H + theme::BORDER + view.shares.len() as i32 * theme::ROW_H };
    let h = Ui::group_height(1) - theme::ROW_H + table_h + BAR_LEAD + BAR_H;
    ui.section("Shared folders", h, |ui| {
        if empty {
            let r = row(ui);
            let text = "No shared folders";
            let x = r.x + (r.w - text_width(Font::Body, text)) / 2;
            let y = r.y + (EMPTY_H - font_height(Font::Body)) / 2;
            ui.canvas().text(Font::Body, x, y, text, theme::text2());
            ui.spacer(EMPTY_H);
        } else {
            let head = row(ui);
            let connected_x = head.w - CONNECTED_W;
            let access_x = connected_x - ACCESS_W;
            for (x, title) in [(theme::CELL_PAD, "Folder"), (access_x, "Access"), (connected_x, "Connected")] {
                ui.canvas().text(Font::Body, head.x + x, head.y + (HEADER_H - font_height(Font::Body)) / 2, title, theme::text2());
            }
            ui.canvas().fill(head.x, head.y + HEADER_H, head.w, theme::BORDER, theme::line());
            ui.spacer(HEADER_H + theme::BORDER);
            for s in &view.shares {
                let r = row(ui);
                if ui.pointer_area(r).pressed {
                    st.selected = s.path.clone();
                    ui.request_frame();
                }
                let chosen = st.selected == s.path;
                if chosen {
                    ui.canvas().fill(r.x, r.y, r.w, r.h, theme::accent());
                }
                let ink = if chosen { theme::on_accent() } else { theme::fg() };
                let text_x = r.x + 2 * theme::CELL_PAD + theme::APP_ICON_S;
                folder_tile(ui, r.x + theme::CELL_PAD, r);
                text_at(ui, text_x, r, r.x + access_x - text_x - theme::CELL_PAD, fs::file_name(&s.path), ink);
                text_at(ui, r.x + access_x, r, ACCESS_W, ACCESS[s.write as usize], ink);
                text_at(ui, r.x + connected_x, r, CONNECTED_W, &connected(view, &s.name).to_string(), ink);
                ui.spacer(theme::ROW_H);
            }
        }
        ui.spacer(BAR_LEAD);
        if right_button(ui, "Add folder...", view.shares.len() < share::MAX) {
            let home = sandbox::home_dir();
            let folders: Vec<String> = fs::read_dir(&home)
                .unwrap_or_default()
                .into_iter()
                .filter(|e| e.is_dir && !e.name.starts_with('.'))
                .map(|e| fs::join(&home, &e.name))
                .filter(|p| !view.shares.iter().any(|s| &s.path == p))
                .collect();
            st.ask = Some(Ask::Add(folders, None));
        }
    });
}

fn chosen_panel(ui: &mut Ui, st: &mut State, s: &Share) {
    ui.section(fs::file_name(&s.path), Ui::group_height(2), |ui| {
        let mut access = s.write as usize;
        if ui.segmented_row("Access", &ACCESS, &mut access) {
            st.error = share::put(&s.path, access == 1, None).err().map(|e| e.message()).unwrap_or("");
            ui.request_frame();
        }
        let r = row(ui);
        text_at(ui, r.x, r, r.w / 2, "Password", theme::fg());
        let width = |label: &str| text_width(Font::Small, label) + 2 * (theme::BTN_PAD + theme::BORDER);
        let total = width("Change...") + theme::ROW_GAP + width("Stop sharing");
        ui.region(Rect { x: r.x + r.w - total, y: r.y + (r.h - theme::CTRL_H) / 2, w: total, h: theme::CTRL_H }, |ui| {
            ui.row(|ui| {
                if ui.button("Change...") {
                    st.ask = Some(Ask::Password(s.path.clone(), String::new()));
                }
                if ui.danger_button("Stop sharing") {
                    st.ask = Some(Ask::Stop(s.path.clone()));
                }
            });
        });
        ui.spacer(theme::ROW_H);
    });
}

fn visitors_panel(ui: &mut Ui, view: &View) {
    if view.visitors.is_empty() {
        return;
    }
    ui.section("Recent visitors", Ui::group_height(view.visitors.len() as i32), |ui| {
        for v in &view.visitors {
            let r = row(ui);
            let when = ago(v.seconds_ago, view.on);
            let when_x = r.x + r.w - text_width(Font::Body, &when);
            let name_x = when_x.min(r.x + r.w / 2);
            text_at(ui, r.x + theme::CELL_PAD, r, name_x - r.x - theme::CELL_PAD, &net::ip_text(v.addr), theme::fg());
            text_at(ui, name_x, r, FOLDER_W.min(when_x - name_x - theme::CELL_PAD), &v.name, theme::fg());
            text_at(ui, when_x, r, r.x + r.w - when_x + theme::CELL_PAD, &when, theme::text2());
            ui.spacer(theme::ROW_H);
        }
    });
}

pub fn page(ui: &mut Ui, st: &mut State) {
    let Some(view) = share::view() else {
        ui.empty_state("Sharing cannot be read");
        return;
    };
    if !view.shares.iter().any(|s| s.path == st.selected) {
        st.selected = view.shares.first().map(|s| s.path.clone()).unwrap_or_default();
    }
    switch_panel(ui, st, &view);
    folders_panel(ui, st, &view);
    if let Some(s) = view.shares.iter().find(|s| s.path == st.selected) {
        chosen_panel(ui, st, s);
    }
    visitors_panel(ui, &view);
    if !st.error.is_empty() {
        ui.error_label(st.error);
    }
}

/// The dialogs of the page; call after the page layout.
pub fn overlay(ui: &mut Ui, st: &mut State) {
    if let Some(mut d) = st.dialog.take() {
        if d.draw(ui) {
            st.dialog = Some(d);
        }
        return;
    }
    let Some(ask) = st.ask.take() else { return };
    st.ask = match ask {
        Ask::Stop(path) => {
            let view = share::view().unwrap_or_default();
            let used = view.shares.iter().find(|s| s.path == path).map(|s| connected(&view, &s.name)).unwrap_or(0);
            let message = match used {
                0 => String::new(),
                1 => String::from("1 computer used it just now."),
                n => format!("{} computers used it just now.", n),
            };
            match ui.dialog_danger(&format!("Stop sharing {}?", fs::file_name(&path)), &message, &["Cancel", "Stop sharing"]) {
                Some(1) => {
                    st.error = share::remove(&path).err().map(|e| e.message()).unwrap_or("");
                    ui.request_frame();
                    None
                }
                Some(_) => None,
                None => Some(Ask::Stop(path)),
            }
        }
        Ask::Password(path, mut password) => {
            let title = format!("New password for {}", fs::file_name(&path));
            let mut entered = false;
            let pressed = ui.form_window(WINDOW, &title, DIALOG_W, theme::ROW_H, &["Cancel", "Change"], false, |ui| {
                let at = ui.place(0, 0);
                let width = ui.width_available();
                entered |= password_field(ui, Rect { x: at.x, y: at.y, w: width, h: theme::ROW_H }, &mut password);
                ui.spacer(theme::ROW_H);
            });
            let confirmed = pressed == Some(1) || entered;
            if confirmed && password.len() >= share::PASSWORD_MIN {
                let write = share::view().is_some_and(|v| v.shares.iter().any(|s| s.path == path && s.write));
                st.error = share::put(&path, write, Some(&password)).err().map(|e| e.message()).unwrap_or("");
                ui.password_wipe(&mut password);
                ui.request_frame();
                None
            } else if pressed == Some(0) {
                ui.password_wipe(&mut password);
                None
            } else {
                Some(Ask::Password(path, password))
            }
        }
        Ask::Add(folders, mut chosen) => {
            let items: Vec<ListItem> =
                folders.iter().map(|p| ListItem::new(ui::Icon::Folder, fs::file_name(p), "")).collect();
            let pressed = ui.form_window(WINDOW, "Add folder", DIALOG_W, CHOOSER_H, &["Cancel", "Add"], false, |ui| {
                ui.list(&items, &mut chosen, CHOOSER_H);
            });
            match pressed {
                Some(0) => None,
                Some(1) => match chosen.and_then(|i| folders.get(i)) {
                    Some(path) => {
                        st.dialog = Some(Dialog::new(path));
                        st.selected = path.clone();
                        ui.request_frame();
                        None
                    }
                    None => Some(Ask::Add(folders, chosen)),
                },
                _ => Some(Ask::Add(folders, chosen)),
            }
        }
    };
}
