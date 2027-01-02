//! Services: the background tasks of apps, each with its switch, and the system's services. What there is and
//! how it stands comes from /proc/services; the switch is the service manager's (docs/system/services.md). Whether an
//! app may run in the background at all is a permission, set on the Privacy page.
use crate::pkg;
use meokit::appicon;
use meokit::fs;
use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::settings;
use meokit::sys;
use meokit::theme_tokens as tokens;
use meokit::ui::{self, theme, Rect, Ui};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The columns at the right of a table: the state, then the switch of a task or "At boot" of a system service.
/// `theme::CELL_PAD` lies between two columns and after the last one.
const STATE_W: i32 = 128;
const RUN_W: i32 = 32;
const BOOT_W: i32 = 64;
/// A table's header down to its line, the status dot to its words, and how far "No tasks" sits below the middle
/// of a row of small text.
const HEADER_H: i32 = theme::DENSE_ROW_H + 2;
const DOT_GAP: i32 = 6;
const EMPTY_DROP: i32 = 3;
/// Task rows shown before the table scrolls.
const TASK_ROWS: i32 = 4;
/// From a panel's top border to the next: what `section` adds to the height it is given.
const SECTION_EXTRA: i32 = 10;

#[derive(Default)]
pub struct State {
    /// The task whose details are shown, by name (rows come and go with apps).
    chosen: String,
    /// Why the last switch or log did not work, under the tables.
    error: &'static str,
    /// Name and icon of the apps that have tasks, read once each.
    apps: Vec<App>,
}

struct App {
    id: String,
    name: String,
    icon: Option<Vec<u8>>,
}

/// One line of /proc/services (docs/system/services.md): the fields the page shows.
struct Service {
    name: String,
    state: String,
    start: String,
    last_end: String,
    on: bool,
    /// Seconds since it ended, if it has and is not running.
    ended_s: Option<u32>,
    owner: String,
}

impl Service {
    fn is_task(&self) -> bool {
        self.owner != "system" && self.owner != "admin"
    }
}

fn read() -> Vec<Service> {
    let text = fs::read_to_string("/proc/services").unwrap_or_default();
    text.lines()
        .skip(1)
        .filter_map(|l| {
            let f: Vec<&str> = l.split(' ').collect();
            (f.len() >= 11).then(|| Service {
                name: f[0].into(),
                state: f[1].into(),
                start: f[3].into(),
                last_end: f[5].into(),
                on: f[8] == "on",
                ended_s: f[9].parse().ok(),
                owner: f[f.len() - 1].into(),
            })
        })
        .collect()
}

/// The words and the dot of a state.
fn state_of(s: &Service) -> (&str, Color) {
    match s.state.as_str() {
        "running" => ("Running", theme::green()),
        "waiting" => ("Waiting", theme::yellow()),
        "starting" => ("Starting", theme::yellow()),
        "stopping" => ("Stopping", theme::yellow()),
        "failed" => ("Failed", theme::red()),
        "not-allowed" => ("Not allowed", theme::text2()),
        "disabled" => ("Off", theme::text2()),
        _ => ("Stopped", theme::text2()),
    }
}

/// What went wrong, if the last end of a program was a failure.
fn failure(last_end: &str) -> Option<String> {
    Some(match last_end {
        "exit:0" => return None,
        "fault" => "it crashed".into(),
        "killed" => "it was killed".into(),
        "limit" => "out of memory".into(),
        other if other.starts_with("exit:") => format!("error {}", &other[5..]),
        other if other.starts_with("nostart:") => "it did not start".into(),
        _ => return None,
    })
}

/// The time of day `ago` seconds before now, as "20:31".
fn clock_before(ago: u32) -> Option<String> {
    let now = settings::time_text()?; // "Fri Dec 18 10:53:02 +07 2026"
    let mut parts = now.split_whitespace().nth(3)?.split(':').map(|p| p.parse::<u32>().ok());
    let seconds = parts.next()?? * 3600 + parts.next()?? * 60 + parts.next()??;
    let then = (seconds + 86400 - ago % 86400) % 86400;
    Some(format!("{:02}:{:02}", then / 3600, then / 60 % 60))
}

/// The one line about the chosen task: that it is not allowed, how it last failed, or else when it starts.
fn status_line(t: &Service) -> String {
    if t.state == "not-allowed" {
        return "Background is off in Privacy".into();
    }
    if t.state != "running" {
        if let Some((why, at)) = failure(&t.last_end).zip(t.ended_s.and_then(clock_before)) {
            return format!("Stopped at {}, {}", at, why);
        }
    }
    match t.start.as_str() {
        "login" => "Starts at login",
        "timer" => "Runs on a timer",
        _ => "Started by hand",
    }
    .into()
}

/// The header of a table in a panel: column titles at their x positions, and a line under them.
fn header(ui: &mut Ui, columns: &[(i32, &str)]) {
    let at = ui.place(0, 0);
    let width = ui.width_available();
    let row_h = HEADER_H;
    let y = at.y + (row_h - font_height(Font::Body)) / 2;
    let s = ui.canvas();
    for (x, title) in columns {
        s.text(Font::Body, at.x + x, y, title, theme::text2());
    }
    s.fill(at.x, at.y + row_h, width, theme::BORDER, theme::line());
    ui.spacer(row_h + theme::BORDER);
}

/// The status dot and the state's words of a row, from `x`.
fn state_cell(ui: &mut Ui, r: Rect, x: i32, s: &Service, ink: Color) {
    let (words, dot) = state_of(s);
    let radius = theme::SP2;
    let y = r.y + (r.h - font_height(Font::Body)) / 2;
    let surf = ui.canvas();
    surf.circle(x + radius, r.y + r.h / 2, radius, dot);
    surf.text(Font::Body, x + 2 * radius + DOT_GAP, y, words, ink);
}

/// The text of a row's first cell, cut to its column.
fn name_cell(ui: &mut Ui, r: Rect, width: i32, text: &str, color: Color) {
    let y = r.y + (r.h - font_height(Font::Body)) / 2;
    let shown = ui::fit_text(Font::Body, text, width - theme::CELL_PAD);
    ui.canvas().text(Font::Body, r.x + theme::CELL_PAD, y, &shown, color);
}

fn show_log(s: &Service) -> &'static str {
    // the log of a task is the user's own: /var/log/services/<name>/<uid>/
    let path = format!("/var/log/services/{}/{}/{}.log", s.name, sys::uid(), s.name);
    if fs::read_to_string(&path).is_err() {
        return "It has written no log";
    }
    if sys::launch(&format!("editor {}", path)) { "" } else { "The log cannot be opened" }
}

fn tasks(ui: &mut Ui, st: &mut State, list: &[Service]) {
    let tasks: Vec<&Service> = list.iter().filter(|s| s.is_task()).collect();
    if tasks.is_empty() {
        st.chosen.clear();
        ui.section("Background tasks", Ui::group_height(1), |ui| {
            let at = ui.place(0, 0);
            let y = at.y + font_height(Font::Small) / 2 + EMPTY_DROP - font_height(Font::Body) / 2;
            ui.canvas().text(Font::Body, at.x, y, "No tasks", theme::text2());
        });
        return;
    }
    if !tasks.iter().any(|t| t.name == st.chosen) {
        st.chosen = tasks[0].name.clone();
    }
    for t in &tasks {
        if !st.apps.iter().any(|a| a.id == t.owner) {
            let name = pkg::info(&t.owner).map(|i| i.name).unwrap_or_else(|| t.owner.clone());
            st.apps.push(App { id: t.owner.clone(), name, icon: pkg::icon(&t.owner) });
        }
    }
    let rows = (tasks.len() as i32).min(TASK_ROWS);
    // the header with its line, the rows, and the detail row
    let h = Ui::group_height(1) - theme::ROW_H + HEADER_H + rows * theme::ROW_H + tokens::DS_ACTION_ROW_H + 3 * theme::BORDER;
    ui.section("Background tasks", h, |ui| {
        let width = ui.width_available();
        let state_x = width - RUN_W - STATE_W - 2 * theme::CELL_PAD;
        let run_x = width - theme::CELL_PAD - text_width(Font::Body, "Run");
        header(ui, &[(theme::CELL_PAD, "Task"), (state_x, "State"), (run_x, "Run")]);
        let top = ui.place(0, 0);
        let first = ui.scroll_rows(Rect { x: top.x, y: top.y, w: width, h: rows * theme::ROW_H }, theme::ROW_H, tasks.len());
        for t in tasks.iter().skip(first).take(rows as usize) {
            let at = ui.place(0, 0);
            let row = Rect { x: at.x, y: at.y, w: width, h: theme::ROW_H };
            let switch_x = width - theme::CELL_PAD - theme::SWITCH_W;
            if ui.pointer_area(Rect { w: switch_x, ..row }).pressed {
                st.chosen = t.name.clone();
            }
            let chosen = st.chosen == t.name;
            let ink = if chosen { theme::on_accent() } else { theme::fg() };
            if chosen {
                ui.canvas().fill(row.x, row.y, width, row.h, theme::accent());
            }
            // a toggle takes clicks on all it is given: give it the switch alone, so that the rest of the row
            // only chooses the task
            let allowed = t.state != "not-allowed";
            let mut on = t.on && allowed;
            let mut used = false;
            ui.region(Rect { x: row.x + switch_x, w: theme::SWITCH_W, ..row }, |ui| used = ui.toggle_enabled("", &mut on, allowed));
            ui.spacer(theme::ROW_H);
            if used {
                st.chosen = t.name.clone();
                st.error = if sys::service_switch(&t.name, on) { "" } else { "The switch was not saved" };
                ui.request_frame();
            }
            let task = &t.name[t.name.find('.').map_or(0, |i| i + 1)..];
            let icon_x = row.x + theme::CELL_PAD;
            let text_x = icon_x + theme::APP_ICON_S + theme::CELL_PAD;
            let mut app = t.owner.as_str();
            if let Some(a) = st.apps.iter().find(|a| a.id == t.owner) {
                app = &a.name;
                let y = row.y + (row.h - theme::APP_ICON_S) / 2;
                appicon::draw(ui.canvas(), icon_x, y, theme::APP_ICON_S, a.icon.as_deref(), &a.id, &a.name);
            }
            let shown = ui::fit_text(Font::Body, &format!("{}: {}", app, task), row.x + state_x - theme::CELL_PAD - text_x);
            ui.canvas().text(Font::Body, text_x, row.y + (row.h - font_height(Font::Body)) / 2, &shown, ink);
            state_cell(ui, row, row.x + state_x, t, ink);
        }
        ui.spacer(theme::BORDER + theme::SP2 + 1); // no line: the detail belongs to the chosen row
        if let Some(t) = tasks.iter().find(|t| t.name == st.chosen) {
            let text = status_line(t);
            let button = "Show log";
            let w = text_width(Font::Small, button) + 2 * (theme::BTN_PAD + theme::BORDER);
            ui.row(|ui| {
                ui.muted(&text);
                ui.push_right(w);
                if ui.button(button) {
                    st.error = show_log(t);
                }
            });
        }
    });
}

/// The system services. The panel ends after its last row; a list too long for `height` scrolls.
fn system(ui: &mut Ui, list: &[Service], height: i32) {
    let system: Vec<&Service> = list.iter().filter(|s| !s.is_task()).collect();
    let frame = Ui::group_height(0) + HEADER_H + theme::BORDER;
    let room = ((height - frame) / theme::ROW_H).clamp(1, (system.len() as i32).max(1));
    ui.section("System services", frame + room * theme::ROW_H, |ui| {
        let width = ui.width_available();
        let boot_x = width - BOOT_W - theme::CELL_PAD;
        let state_x = boot_x - STATE_W - theme::CELL_PAD;
        header(ui, &[(theme::CELL_PAD, "Service"), (state_x, "State"), (boot_x, "At boot")]);
        let top = ui.place(0, 0);
        let first = ui.scroll_rows(Rect { x: top.x, y: top.y, w: width, h: room * theme::ROW_H }, theme::ROW_H, system.len());
        for s in system.iter().skip(first).take(room as usize) {
            let at = ui.place(0, 0);
            let r = Rect { x: at.x, y: at.y, w: width, h: theme::ROW_H };
            name_cell(ui, r, state_x - theme::CELL_PAD, &s.name, theme::fg());
            state_cell(ui, r, r.x + state_x, s, theme::fg());
            let y = r.y + (r.h - font_height(Font::Body)) / 2;
            ui.canvas().text(Font::Body, r.x + boot_x, y, if s.on { "On" } else { "Off" }, theme::text2());
            ui.spacer(theme::ROW_H);
        }
    });
}

pub fn page(ui: &mut Ui, st: &mut State) {
    let list = read();
    tasks(ui, st, &list);
    let error_h = if st.error.is_empty() { 0 } else { theme::CTRL_H };
    let height = ui.height_available() - SECTION_EXTRA - error_h;
    system(ui, &list, height);
    if !st.error.is_empty() {
        ui.colored(st.error, theme::text_red());
    }
}
