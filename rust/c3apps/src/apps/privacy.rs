//! The Privacy page of System Settings: which app may use which guarded part of the system. The apps at the
//! left, the chosen app's permissions at the right. A choice writes the kernel's grant store and takes effect at
//! once (the next call of a running app is already checked against it; "Generated code" applies to programs
//! started afterwards). Apps of the system image are not listed: they always have access.
use crate::pkg;
use meokit::sandbox::{self, AppInfo, Origin, Permission, Status};
use meokit::fs;
use meokit::settings;
use meokit::sys::{self, AdminAnswer};
use meokit::ui::{theme, Rect, Ui};
use meokit::ui_extra::ButtonKind;
use alloc::string::String;
use alloc::vec::Vec;

/// The app list, and the space between its divider and the permissions (the design's).
const LIST_W: i32 = 144;
const LIST_GAP: i32 = 8;
/// Rows the design shows before a list scrolls.
const ROWS: i32 = 8;
/// From a panel's top border to the next: what `section` adds to the height it is given.
const SECTION_EXTRA: i32 = 10;
/// Between the last panel and the footer buttons.
const FOOTER_GAP: i32 = 18;

const CHOICES: [&str; 3] = ["Ask", "Allow", "Deny"];
const STATES: [Status; 3] = [Status::NotAsked, Status::Allowed, Status::Denied];

/// The choices of "Lock screen after" and what each stores (session.idle_lock_min; 0 = never).
const IDLE_CHOICES: [&str; 7] = ["Never", "1 minute", "5 minutes", "10 minutes", "15 minutes", "30 minutes", "1 hour"];
const IDLE_MINUTES: [i32; 7] = [0, 1, 5, 10, 15, 30, 60];

#[derive(Default)]
pub struct State {
    app: usize,
    /// The app table, read again only when the kernel says it changed
    apps: Vec<AppInfo>,
    /// Their icons, by the same index
    icons: Vec<Option<Vec<u8>>>,
    version: u32,
    /// An app to choose as soon as the table has it (a launch named it)
    wanted: Option<String>,
}

impl State {
    /// Show the permissions of the app with this id.
    pub fn select(&mut self, id: Option<&String>) {
        self.wanted = id.cloned();
    }
}

/// The permissions of `a` that have a row: the ones it asks for that this system enforces.
fn shown(a: &AppInfo) -> Vec<Permission> {
    Permission::ALL.iter().copied().filter(|p| a.asks(*p) && p.enforced()).collect()
}

fn permissions(ui: &mut Ui, a: &AppInfo, rows: i32) {
    let all = shown(a);
    let w = ui.width_available();
    let at = ui.place(0, 0);
    let first = ui.scroll_rows(Rect { x: at.x, y: at.y, w, h: rows * theme::ROW_H }, theme::ROW_H, all.len());
    for p in all.iter().copied().skip(first).take(rows.max(0) as usize) {
        // the vendor's apps start allowed to run generated code, so there is nothing to ask: Allow or Deny
        let skip = usize::from(p == Permission::Jit && a.origin == Origin::FirstParty && a.status(p) != Status::NotAsked);
        let (choices, states) = (&CHOICES[skip..], &STATES[skip..]);
        let was = states.iter().position(|s| *s == a.status(p)).unwrap_or(0);
        let mut now = was;
        if ui.segmented_row(p.title(), choices, &mut now) && now != was {
            sandbox::set_state(&a.id, p, states[now]);
        }
    }
}

fn app_permissions(ui: &mut Ui, st: &mut State, height: i32) {
    ui.section("App permissions", height, |ui| {
        let rows = ((height - Ui::group_height(0)) / theme::ROW_H).clamp(1, ROWS);
        let apps = &st.apps;
        if apps.is_empty() {
            // centred between the panel's top and bottom lines: `empty_state` would centre down to the
            // bottom of the window
            let fh = meokit::gfx::font_height(meokit::gfx::Font::Small);
            let lead = fh - fh / 2 + theme::BORDER + theme::PANEL_PAD_TOP;  // from the top line to the content
            let w = ui.width_available();
            let r = ui.place(w, height - 2 * lead);
            let font = meokit::gfx::Font::Body;
            let (tw, th) = (meokit::gfx::text_width(font, "No apps"), meokit::gfx::font_height(font));
            ui.canvas().text(font, r.x + (r.w - tw) / 2, r.y + (r.h - th) / 2, "No apps", theme::text2());
            return;
        }
        st.app = st.app.min(apps.len() - 1);
        let top = ui.place(0, 0);
        ui.canvas().fill(top.x + LIST_W, top.y, theme::BORDER, rows * theme::ROW_H, theme::line());
        // the list may change the choice before the permissions are drawn
        let mut chosen = st.app;
        let shown_app = &apps[chosen];
        ui.columns(
            LIST_W,
            |ui| {
                let names: Vec<(&str, &str, Option<&[u8]>)> =
                    apps.iter().zip(&st.icons).map(|(a, i)| (a.id.as_str(), a.name.as_str(), i.as_deref())).collect();
                ui.app_list(&names, &mut chosen, rows);
            },
            // `columns` leaves SP4 between its two sides, here and in the call that moves to the design's x
            |ui| ui.columns(theme::BORDER + LIST_GAP - 2 * theme::SP4, |_| {}, |ui| permissions(ui, shown_app, rows)),
        );
        if chosen != st.app {
            st.app = chosen;
            ui.request_frame();
        }
    });
}

/// The Developer switch: turning it on takes an administrator's consent, off takes effect at once.
fn developer_row(ui: &mut Ui) {
    let mut on = sandbox::developer();
    if !ui.toggle("Developer tools in ~/Developer", &mut on) {
        return;
    }
    if !on {
        sandbox::set_developer(false);
        return;
    }
    let passwd = fs::read_to_string("/etc/passwd").unwrap_or_default();
    let uid = sys::uid();
    let name = passwd.lines().map(|l| l.split(':').collect::<Vec<&str>>()).find(|f| f.len() > 2 && f[2].parse() == Ok(uid));
    if let Some(name) = name.map(|f| f[0]) {
        if sys::admin_request("developer-on", name) == AdminAnswer::Granted {
            sandbox::set_developer(true);
        }
    }
}

pub fn pane(ui: &mut Ui, st: &mut State) {
    let version = sandbox::version();
    if version != st.version {
        st.apps = sandbox::apps().into_iter().filter(|a| !a.system).collect();
        st.icons = st.apps.iter().map(|a| pkg::icon(&a.id)).collect();
        st.version = version;
    }
    if let Some(id) = st.wanted.take() {
        if let Some(i) = st.apps.iter().position(|a| a.id == id) {
            st.app = i;
        }
    }
    let remote_h = Ui::group_height(2);
    let lock_h = Ui::group_height(1);
    let height = ui.height_available() - SECTION_EXTRA - (remote_h + SECTION_EXTRA) - (lock_h + SECTION_EXTRA) - theme::CTRL_H - FOOTER_GAP;
    app_permissions(ui, st, height);
    // the kernel reads this setting in sbx_remote_allowed()
    ui.section("Developer and remote access", remote_h, |ui| {
        developer_row(ui);
        let mut remote = settings::get_bool("privacy.remote_dev", true);
        if ui.toggle("Screen and input over SSH", &mut remote) {
            settings::set_bool("privacy.remote_dev", remote);
        }
    });
    ui.section("Lock", lock_h, |ui| {
        let minutes = settings::get_int("session.idle_lock_min", 10);
        // a value set on the console between two choices shows as the one below it
        let was = IDLE_MINUTES.iter().rposition(|m| *m <= minutes).unwrap_or(0);
        let mut now = was;
        ui.label_row("Lock screen after", |ui| {
            ui.dropdown(&IDLE_CHOICES, &mut now);
        });
        if now != was {
            settings::set_int("session.idle_lock_min", IDLE_MINUTES[now]);
        }
    });
    if ui.footer_row("", &[("Reset all permissions", ButtonKind::Danger, true)]).is_some() {
        sandbox::reset_all();
    }
}
