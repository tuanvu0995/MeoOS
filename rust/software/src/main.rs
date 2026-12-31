//! Software: every installed app, Install of a package file, Remove; the languages of the text editor.
//!
//!   software              five tabs. Installed: App / Source / Version / Size, a Remove button for packages.
//!                         Available (repos.rs): what added repositories offer, Install and Update.
//!                         Repositories (repos.rs): those that were added, Add... and Remove.
//!                         Languages: one row per language of the text editor, with Install or Remove
//!                         Drivers (drivers.rs): devices without a driver, Install, Restart
//!   software --drivers    the same, opened on Drivers (the notice "No driver found" starts it like this)
//!   software --languages  the same, opened on Languages (the Editor starts it like this)
//!   software <file>       the same, and at once the question whether to install that package
//!   software --codecs [<film>]  only the window that installs the media codecs (codecs.rs); status 0
//!                         when they are installed, 1 when not. A process of its own, also while Software runs
//!
//! Questions and refusals are windows of their own over the list. Everything goes through `pkgcore` (the
//! kernel's installer), `meokit::sandbox` (where an app comes from) and `meokit::appicon` (the system's icon
//! routine); this file is only the windows. Checking and installing a package run in the kernel's background job,
//! with a meter row above the status bar, which is not there while a question waits for its answer. Removing blocks
//! in the kernel, so its question first shows its buttons disabled, then the call is made, and the window closes
//! when it returns.
//!
//! The measures are those of the design boards ("Software" and "Software dialogs"). Sizes of a window are given
//! as asked from the display server, which adds the title bar, its line and the top border.
#![no_std]
#![no_main]

extern crate alloc;

mod cli;
mod codecs;
mod devtools;
mod devtools_rules;
mod drivers;
mod repos;
mod task;

use drivers::Drivers;
use pkgcore::pkg;
use repos::Repos;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::cell::Cell;
use core::ffi::{c_char, c_int};
use meokit::appicon;
use meokit::gfx::{font_height, text_width, Color, Font};
#[cfg(not(feature = "design-sample"))]
use meokit::sandbox::{self, Origin};
use meokit::size;
use meokit::sys;
use meokit::theme::{self, APP_ICON_S, BORDER, BTN_PAD, CELL_PAD, CTRL_H, HEAD_H, METER_H, ROW_GAP, SCROLL_W, STATUS_BAR_H, TAB_H};
use meokit::theme_tokens::{DS_ACTION_ROW_H as ROW_H, DS_APP_ICON_L as APP_ICON_L, DS_DIALOG_PAD as PAD, DS_TITLE_H};
use meokit::ui::{self, fit_text, key, Rect, Ui};
use meokit::win;

/// What Source shows for an app of the system itself and for a package signed by its vendor. Every other app
/// shows nothing.
const BUILT_IN: &str = "Built-in";

// the windows as the design draws them, frame and title bar included
const fn asked(height: i32) -> i32 {
    height - DS_TITLE_H - 2 * theme::BORDER
}
const LIST_W: i32 = 560;
const LIST_H: i32 = asked(356);
/// The argument that opens the tab of the languages, and that tab. A build without user processes has no packages.
const LANGUAGES_ARG: &str = "--languages";
const LANGUAGES: usize = 3;
const DRIVERS_ARG: &str = "--drivers";
const DRIVERS: usize = 4;
/// The rows of the languages (design board "Languages").
const LANGUAGE_ROW_H: i32 = 28;
pub(crate) const QUESTION_W: i32 = 360;
const QUESTION_H: i32 = asked(152);
const REFUSAL_H: i32 = asked(120);

/// The columns of the list from the right: the action, then Size, Version and Source. Name takes the rest.
const ACTION_W: i32 = 64;
const SIZE_W: i32 = 48;
const VERSION_W: i32 = 88;
const SOURCE_W: i32 = 96;

/// From the icon of a question to its text.
const TEXT_GAP: i32 = 12;
/// The middle of each line of a question, from the top of the window's content.
const TITLE_MID: i32 = 18;
const FIRST_MID: i32 = 40;
const SECOND_MID: i32 = 64;
const THIRD_MID: i32 = 88;
const LINE_STEP: i32 = THIRD_MID - SECOND_MID;
const REASON_MID: i32 = 42;

/// How often the list looks whether an app was installed or removed elsewhere.
const LOOK_MS: u32 = 1000;
/// How often the meter of a running check or installation is redrawn.
const METER_MS: u32 = 100;
/// The height of the meter row under its top line.
pub(crate) const METER_ROW_H: i32 = 28;
/// Where the bar of the meter starts, and the column at the right edge for its numbers. The bar ends before that
/// column, so it does not move when the numbers change, and grows with the window.
const METER_BAR_X: i32 = 242;
const METER_VALUE_W: i32 = 104;

/// One app of the list.
struct Row {
    app: pkg::Info,
    source: String,
    /// What the Size column shows.
    size: String,
    /// A package: it can be removed. An app in the read-only system image cannot, nor a library an app uses.
    package: bool,
}

/// The apps of the system, then the packages, each by name. The kernel knows which programs of the image are apps to
/// a user, and their names (system_apps in kernel/pkg_format.c); the others have no name. Where an app comes from is
/// the sandbox's record (app_origin_of_id() in include/sandbox.h), never anything a package says about itself.
#[cfg(not(feature = "design-sample"))]
fn rows() -> Vec<Row> {
    let known = sandbox::apps();
    let origin = |id: &str| known.iter().find(|k| k.id == id).map_or(Origin::ThirdParty, |k| k.origin);
    let row = |app: pkg::Info, built_in: bool, package: bool| {
        let source = if built_in { BUILT_IN } else { "" };
        Row { source: String::from(source), size: size::short(app.size.into()), package, app }
    };
    let mut rows: Vec<Row> = known
        .iter()
        .filter(|k| k.origin == Origin::System)
        .filter_map(|k| pkg::info(&k.id))
        .filter(|app| !app.name.is_empty())
        .map(|app| row(app, true, false))
        .collect();
    rows.sort_by(|a, b| a.app.name.cmp(&b.app.name));
    for app in pkg::list() {
        // a library has no origin in the sandbox: only the vendor's key can have signed it
        let built_in = app.library || origin(&app.id) != Origin::ThirdParty;
        let removable = !app.library || pkg::users(&app.id) == 0;
        rows.push(row(app, built_in, removable));
    }
    let state = pkg::codecs();
    if !state.installed.is_empty() {
        let app = pkg::Info {
            id: String::from(codecs::ID),
            name: String::from(codecs::NAME),
            version: String::from(codecs::shown_version(&state.installed)),
            vcode: 0,
            size: state.bytes as u32,
            vendor: false,
            library: false,
            icon: Some(Vec::from(codecs::ICON)),
        };
        rows.push(Row { source: String::from(codecs::SOURCE), size: size::short(state.bytes), package: true, app });
    }
    rows
}

/// The apps of the design boards, only in a build with DESIGN_SAMPLE=1 (tools/design/design-check.py).
#[cfg(feature = "design-sample")]
fn rows() -> Vec<Row> {
    let row = |id: &str, name: &str, version: &str, size: &str, package: bool| Row {
        app: pkg::Info {
            id: String::from(id),
            name: String::from(name),
            version: String::from(version),
            vcode: 0,
            size: 0,
            vendor: !package,
            library: false,
            icon: pkg::icon(id),
        },
        source: String::from(if package { "" } else { BUILT_IN }),
        size: String::from(size),
        package,
    };
    alloc::vec![
        row("terminal", "Terminal", "0.4.1", "1.4M", false),
        row("editor", "Editor", "0.4.1", "920K", false),
        row("paint", "Paint", "0.2.0", "2.1M", true),
        row("calculator", "Calculator", "1.0.0", "310K", true),
    ]
}

/// The background job this window follows.
struct Work {
    file: String,
    /// The first pass over the package only checks it, the second installs it.
    checking: bool,
    /// The installation replaces an older version. None for a job of an earlier window until its header is read.
    update: Option<bool>,
}

/// A checked package file whose installation is to be asked about.
struct Checked {
    file: String,
    app: pkg::Info,
    /// The frames shown when the check ended: the question waits for one more, the first without the meter row.
    /// It opens over the window as last shown, and a frame's closure may run twice before that changes.
    since: u32,
}

/// What the list window does next.
enum Next {
    Install(String),
    Remove(pkg::Info),
    /// A language goes and comes without a question: it has no data and can be installed again.
    InstallLanguage(String),
    RemoveLanguage { id: String, name: String },
}

/// One line of text, its middle at `mid` of the content.
pub(crate) fn write(ui: &mut Ui, x: i32, mid: i32, font: Font, text: &str, color: Color) {
    ui.canvas().text(font, x, mid - font_height(font) / 2, text, color);
}

pub(crate) fn button_w(label: &str) -> i32 {
    text_width(Font::Small, label) + 2 * (BTN_PAD + BORDER)
}

/// The buttons of a question at its lower right, the one that does it last and colored. `first` is set in the
/// window's first frame: a question that destroys something opens on Cancel, any other on its last button.
/// Returns the pressed one; Escape is the first of two.
pub(crate) fn answer(ui: &mut Ui, buttons: &[&str], danger: bool, enabled: bool, first: bool) -> Option<usize> {
    let mut pressed = None;
    let total: i32 = buttons.iter().map(|b| button_w(b) + ROW_GAP).sum::<i32>() - ROW_GAP;
    ui.spacer(ui.height_available() - PAD - CTRL_H);
    ui.row_h(CTRL_H, |ui| {
        ui.spacer(ui.width_available() - PAD - total);
        for (i, b) in buttons.iter().enumerate() {
            let last = i + 1 == buttons.len();
            if first && ((danger && i == 0) || (!danger && last)) {
                ui.focus_next();
            }
            let hit = match (last, danger) {
                (false, _) => ui.button_enabled(b, enabled),
                (true, false) => ui.primary_button_enabled(b, enabled),
                (true, true) => ui.danger_button_enabled(b, enabled),
            };
            if hit {
                pressed = Some(i);
            }
        }
    });
    match ui.key_pressed().map(|k| k.code) {
        Some(key::ESC) if enabled => Some(0),
        _ => pressed,
    }
}

/// A question in a window over the list: `body` draws it (and is told whether it still takes input), the last button
/// runs `job`. The job blocks, so first a frame with disabled buttons is shown; the window closes when it is done.
fn question(ui: &mut Ui, buttons: &[&str], danger: bool, body: impl Fn(&mut Ui, bool), job: impl FnMut()) {
    question_of(ui, "Software", QUESTION_H, buttons, danger, true, body, job);
}

/// `question` under another title or of another height. Without `focus_button` the body takes the keyboard itself (a text field).
pub(crate) fn question_of(ui: &mut Ui, title: &str, height: i32, buttons: &[&str], danger: bool,
                          focus_button: bool, body: impl Fn(&mut Ui, bool), mut job: impl FnMut()) {
    let mut first = focus_button;
    let mut wanted = false;
    let mut disabled_from = None; // the frame count when the buttons were first drawn disabled
    // a question keeps its size: its third title bar button is grey
    let window = win::Opts { title, size: (QUESTION_W, height), ..win::Opts::default() };
    ui.run_over_with(&window, |ui| {
        ui.edge_to_edge();
        body(ui, !wanted);
        let pressed = answer(ui, buttons, danger, !wanted, core::mem::take(&mut first));
        if wanted {
            // the job blocks: not before a frame with the disabled buttons is on the screen
            if ui.frames_shown() > *disabled_from.get_or_insert(ui.frames_shown()) {
                job();
                ui.close();
            }
            ui.request_frame();
        }
        match pressed {
            Some(i) if i + 1 == buttons.len() => {
                wanted = true;
                ui.request_frame();
            }
            Some(_) => ui.close(),
            None => {}
        }
    });
}

/// The icon at the upper left of a question and its bold title beside it. Returns where the text column starts.
fn head(ui: &mut Ui, app: &pkg::Info, title: &str) -> i32 {
    let x = PAD + APP_ICON_L + TEXT_GAP;
    let room = ui.width_available() - x - PAD;
    appicon::draw(ui.canvas(), PAD, PAD, APP_ICON_L, app.icon.as_deref(), &app.id, &app.name);
    write(ui, x, TITLE_MID, Font::Bold, &fit_text(Font::Bold, title, room), theme::fg());
    x
}

/// `old` is the installed version if this one is newer: the question is then about an update. `also` is what is
/// installed along with it, its name and the size of the two together.
fn ask_install(ui: &mut Ui, app: &pkg::Info, old: Option<&str>, also: Option<&(String, String)>, job: impl FnMut()) {
    let action = if old.is_some() { "Update" } else { "Install" };
    let version = match old {
        Some(old) => format!("{} to {}", old, app.version),
        None => app.version.clone(),
    };
    let body = |ui: &mut Ui, _| {
        let x = head(ui, app, &format!("{} {}?", action, app.name));
        let right = ui.width_available() - PAD;
        let value = |ui: &mut Ui, y: i32, label: &str, value: &str, color| {
            let value = fit_text(Font::Body, value, right - x - text_width(Font::Body, label) - TEXT_GAP);
            write(ui, x, y, Font::Body, label, theme::fg());
            write(ui, right - text_width(Font::Body, &value), y, Font::Body, &value, color);
        };
        // The sandbox has no record of this package yet: the signature that was just checked decides.
        // Only a package of the system's vendor has a Source to show.
        if app.vendor {
            value(ui, FIRST_MID, "Source", BUILT_IN, theme::fg());
            value(ui, SECOND_MID, "Version", &version, theme::text2());
        } else {
            value(ui, FIRST_MID, "Version", &version, theme::text2());
        }
        if let Some((name, total)) = also {
            let at = if app.vendor { THIRD_MID } else { SECOND_MID };
            value(ui, at, "Also installs", name, theme::text2());
            value(ui, at + LINE_STEP, "Total size", total, theme::text2());
        }
    };
    let extra = if also.is_some() { 2 * LINE_STEP } else { 0 };
    question_of(ui, "Software", QUESTION_H + extra, &["Cancel", action], false, true, body, job);
}

/// `job` is told whether the app's data goes as well.
fn ask_remove(ui: &mut Ui, app: &pkg::Info, mut job: impl FnMut(bool)) {
    let purge = Cell::new(false);
    let body = |ui: &mut Ui, enabled| {
        let x = head(ui, app, &format!("Remove {}?", app.name));
        ui.spacer(FIRST_MID - CTRL_H / 2);
        ui.row_h(CTRL_H, |ui| {
            ui.spacer(x);
            let mut tick = purge.get();
            ui.checkbox("Also delete its data", &mut tick);
            if enabled {
                purge.set(tick);
            }
        });
    };
    question(ui, &["Cancel", "Remove"], true, body, || job(purge.get()));
}

/// "Could not install <name>" with the reason in one dim line (the texts of pkg_strerror fit).
pub(crate) fn failed(ui: &mut Ui, what: &str, name: &str, why: &str) {
    let mut first = true;
    ui.run_over("Software", QUESTION_W, REFUSAL_H, |ui| {
        ui.edge_to_edge();
        let room = ui.width_available() - 2 * PAD;
        let title = format!("Could not {} {}", what, name);
        write(ui, PAD, TITLE_MID, Font::Bold, &fit_text(Font::Bold, &title, room), theme::fg());
        write(ui, PAD, REASON_MID, Font::Body, &fit_text(Font::Body, why, room), theme::text2());
        if answer(ui, &["OK"], false, true, core::mem::take(&mut first)).is_some() {
            ui.close();
        }
    });
}

/// The name a refused package is called by: a refused package has no name to be trusted.
fn file_name(file: &str) -> &str {
    file.rsplit('/').next().unwrap_or(file)
}

/// Start the check of a package file; the question follows when it is done.
fn check(ui: &mut Ui, file: String) -> Option<Work> {
    match pkg::start_verify(&file) {
        Ok(()) => Some(Work { file, checking: true, update: None }),
        Err(e) => {
            failed(ui, "install", file_name(&file), &e);
            None
        }
    }
}

/// Start to install a language of the system image. The installer checks it as any package; there is nothing to
/// ask about.
fn install_language(ui: &mut Ui, file: String) -> Option<Work> {
    match pkg::start_install(&file) {
        Ok(()) => Some(Work { file, checking: false, update: Some(false) }),
        Err(e) => {
            failed(ui, "install", file_name(&file), &e);
            None
        }
    }
}

/// A job ended: a checked package is to be asked about, or say why it failed.
fn finished(ui: &mut Ui, work: Work, result: Result<pkg::Info, String>) -> Option<Checked> {
    match result {
        Err(e) => {
            // a full disk is refused with the two figures
            let plan = pkg::plan(&work.file);
            let why = if plan.need > plan.free {
                format!("Needs {} of disk, {} free.", size::short(plan.need), size::short(plan.free))
            } else {
                // a library that apps need as it is: say which
                let apps = if pkg::is_needed(&e) { pkg::needed_by(&work.file) } else { Vec::new() };
                match apps.as_slice() {
                    [] => e,
                    [app] => format!("needed by {}", app),
                    [app, more @ ..] => format!("needed by {} and {} more", app, more.len()),
                }
            };
            failed(ui, "install", file_name(&work.file), &why);
            None
        }
        Ok(app) => work.checking.then(|| Checked { file: work.file, app, since: ui.frames_shown() }),
    }
}

/// Ask whether to install a checked package, and start to if so.
fn confirm(ui: &mut Ui, checked: Checked) -> Option<Work> {
    let Checked { file, app, .. } = checked;
    let old = pkg::older_version(&app.id, app.vcode);
    let also = pkg::plan(&file)
        .library
        .map(|(_, name, bytes)| (name, size::short(u64::from(bytes) + u64::from(app.size))));
    let mut answer = None;
    ask_install(ui, &app, old.as_deref(), also.as_ref(), || answer = Some(pkg::start_install(&file)));
    match answer {
        Some(Ok(())) => Some(Work { file, checking: false, update: Some(old.is_some()) }),
        Some(Err(e)) => {
            failed(ui, "install", &app.name, &e);
            None
        }
        None => None,
    }
}

/// The meter row above the status bar: what is being done, a bar, and how much of the package has been read.
pub(crate) fn meter(ui: &mut Ui, label: &str, done: u32, total: u32) {
    let (w, h) = (ui.canvas().w, ui.canvas().h);
    let y = h - STATUS_BAR_H - BORDER - METER_ROW_H;
    ui.canvas().fill(0, y, w, BORDER + METER_ROW_H, theme::bg());
    ui.canvas().fill(0, y, w, BORDER, theme::line());
    let value = format!("{} / {}", size::short(done.into()), size::short(total.into()));
    let value_right = w - CELL_PAD;
    let bar_w = (value_right - METER_VALUE_W - CELL_PAD - METER_BAR_X).max(0);
    let mid = y + BORDER + METER_ROW_H / 2;
    write(ui, CELL_PAD, mid, Font::Body, &fit_text(Font::Body, label, METER_BAR_X - 2 * CELL_PAD), theme::fg());
    write(ui, value_right - text_width(Font::Body, &value), mid, Font::Body, &value, theme::text2());
    let filled = (bar_w as u64 * done as u64 / total.max(1) as u64) as i32;
    ui.canvas().fill(METER_BAR_X, mid - METER_H / 2, bar_w, METER_H, theme::bar_bg());
    ui.canvas().fill(METER_BAR_X, mid - METER_H / 2, filled.min(bar_w), METER_H, theme::teal());
}

fn remove(ui: &mut Ui, app: &pkg::Info) {
    let mut result = Ok(());
    ask_remove(ui, app, |purge| result = pkg::remove(&app.id, if purge { pkg::PURGE } else { 0 }));
    if let Err(e) = result {
        failed(ui, "remove", &app.name, &e);
    }
}

/// The list of the languages from `top`: name, size, and the one thing to do with it. Returns what was asked for.
fn languages(ui: &mut Ui, list: &[pkg::Language], busy: bool, top: i32, foot: i32) -> Option<Next> {
    let (w, h) = (ui.canvas().w, ui.canvas().h);
    // both buttons as wide as the wider label, so that they line up
    let button_x = w - CELL_PAD - button_w("Install");
    let size_right = button_x - 2 * CELL_PAD;
    let area = Rect { x: 0, y: top, w, h: (h - top - STATUS_BAR_H - foot).max(0) };
    let first = ui.scroll_rows(area, LANGUAGE_ROW_H, list.len());
    let shown = (area.h / LANGUAGE_ROW_H) as usize;

    let mut asked = None;
    for language in list.iter().skip(first).take(shown) {
        ui.row_h(LANGUAGE_ROW_H, |ui| {
            let y = ui.place(0, LANGUAGE_ROW_H).y;
            let mid = y + LANGUAGE_ROW_H / 2;
            let size = size::short(language.size.into());
            let size_x = size_right - text_width(Font::Body, &size);
            let name = fit_text(Font::Body, &language.name, size_x - 2 * CELL_PAD);
            write(ui, CELL_PAD, mid, Font::Body, &name, theme::fg());
            write(ui, size_x, mid, Font::Body, &size, theme::text2());
            ui.spacer(button_x - ROW_GAP);
            if language.installed {
                if ui.button_w("Remove", button_w("Install"), false, !busy) {
                    asked = Some(Next::RemoveLanguage { id: language.id.clone(), name: language.name.clone() });
                }
            } else if ui.button_w("Install", button_w("Install"), true, !busy) {
                asked = language.file.clone().map(Next::InstallLanguage);
            }
        });
    }
    asked
}

/// The table, from the top edge of the window to `foot` pixels above the status bar. Returns the row whose Remove
/// button was pressed.
fn table(ui: &mut Ui, rows: &[Row], busy: bool, top: i32, foot: i32) -> Option<usize> {
    let (w, h) = (ui.canvas().w, ui.canvas().h);
    let area = Rect { x: 0, y: top + HEAD_H + BORDER, w, h: (h - top - HEAD_H - BORDER - STATUS_BAR_H - foot).max(0) };
    let shown = (area.h / ROW_H) as usize;
    // the columns end before the scroll bar, when there is one
    let bar = if rows.len() > shown { SCROLL_W } else { 0 };
    let action_x = w - bar - CELL_PAD - ACTION_W;
    let size_right = action_x - 2 * CELL_PAD;
    let version_x = action_x - SIZE_W - VERSION_W;
    let source_x = version_x - SOURCE_W;
    let name_x = CELL_PAD + APP_ICON_S + CELL_PAD;

    let dim = theme::text2();
    let head_y = top + HEAD_H / 2;
    write(ui, CELL_PAD, head_y, Font::Body, "App", dim);
    write(ui, source_x, head_y, Font::Body, "Source", dim);
    write(ui, version_x, head_y, Font::Body, "Version", dim);
    write(ui, size_right - text_width(Font::Body, "Size"), head_y, Font::Body, "Size", dim);
    ui.canvas().fill(0, top + HEAD_H, w, BORDER, theme::line());

    let first = ui.scroll_rows(area, ROW_H, rows.len());

    let mut remove = None;
    ui.spacer(area.y - top);
    for (i, row) in rows.iter().enumerate().skip(first).take(shown) {
        ui.row_h(ROW_H, |ui| {
            let y = ui.place(0, ROW_H).y;
            let app = &row.app;
            appicon::draw(ui.canvas(), CELL_PAD, y + (ROW_H - APP_ICON_S) / 2, APP_ICON_S, app.icon.as_deref(), &app.id, &app.name);
            let text_y = y + ROW_H / 2;
            let name = fit_text(Font::Body, &app.name, source_x - CELL_PAD - name_x);
            write(ui, name_x, text_y, Font::Body, &name, theme::fg());
            write(ui, source_x, text_y, Font::Body, &row.source, dim);
            write(ui, version_x, text_y, Font::Body, &fit_text(Font::Body, &app.version, VERSION_W - CELL_PAD), dim);
            write(ui, size_right - text_width(Font::Body, &row.size), text_y, Font::Body, &row.size, theme::fg());
            if row.package {
                // the row has used the empty place above; go on to the last column
                ui.spacer(action_x - ROW_GAP);
                if ui.button_enabled("Remove", !busy) {
                    remove = Some(i);
                }
            }
        });
    }
    remove
}

/// The windows; `software --codecs` only the codec add-on's.
fn windows(args: Vec<String>) {
    if args.get(1).map(String::as_str) == Some("--codecs") {
        codecs::run(args.get(2).map(String::as_str));
    }
    let mut next = args.get(1).cloned().map(Next::Install);
    let mut checked: Option<Checked> = None;
    let mut apps: Vec<Row> = Vec::new();
    let mut known: Vec<pkg::Language> = Vec::new();
    let mut generation = None;
    // a job that was started by an earlier run of this window goes on: show it
    let mut work = matches!(pkg::progress(), pkg::Job::Running { .. })
        .then(|| Work { file: String::new(), checking: false, update: None });
    // an option, not a file to install
    let option = args.get(1).map(String::as_str).filter(|a| matches!(*a, "--available" | "--repositories" | LANGUAGES_ARG | DRIVERS_ARG));
    let mut tab = match option {
        Some("--available") => 1,
        Some("--repositories") => 2,
        Some(LANGUAGES_ARG) => LANGUAGES,
        Some(DRIVERS_ARG) => DRIVERS,
        _ => 0,
    };
    let (mut repos, mut names_shown) = (Repos::default(), 0);
    let mut drivers = Drivers::default();
    let mut installing = None;
    if option.is_some() {
        next = None;
    }

    ui::run("Software", LIST_W, LIST_H, |ui| {
        ui.min_size(460, 240); // narrower or lower, the layout does not fit
        // launched again while it runs: a package to install, or the languages
        if let Some(file) = ui.open_requested_path() {
            // the option arrives like a file name, joined to the folder of whoever launched
            match file.rsplit('/').next() {
                Some(LANGUAGES_ARG) => tab = LANGUAGES,
                Some(DRIVERS_ARG) => {
                    tab = DRIVERS;
                    drivers.entered();
                }
                _ => next = Some(Next::Install(file)),
            }
        }
        // Once the list, and what the status bar says, are on the screen: windows open over it.
        if ui.frames_shown() > 0 && work.is_none() {
            // the question about a checked package comes before anything asked for meanwhile
            if checked.is_none() {
                match next.take() {
                    #[cfg(feature = "design-sample")]
                    Some(Next::Install(sample)) if sample == "--sample" => samples(ui),
                    Some(Next::Install(file)) => work = check(ui, file),
                    Some(Next::Remove(app)) if app.id == codecs::ID => {
                        codecs::remove(ui);
                        generation = None;
                        repos.entered();
                    }
                    Some(Next::Remove(app)) => remove(ui, &app),
                    Some(Next::InstallLanguage(file)) => work = install_language(ui, file),
                    Some(Next::RemoveLanguage { id, name }) => {
                        if let Err(e) = pkg::remove(&id, 0) {
                            failed(ui, "remove", &name, &e);
                        }
                    }
                    None => {}
                }
            } else if let Some(c) = checked.take_if(|c| ui.frames_shown() > c.since) {
                work = confirm(ui, c);
            }
        }
        let mut running = None;
        if work.is_some() {
            match pkg::progress() {
                pkg::Job::Running { name, id, vcode, done, total } => {
                    if let Some(w) = work.as_mut().filter(|w| !w.checking && w.update.is_none() && !id.is_empty()) {
                        w.update = Some(pkg::older_version(&id, vcode).is_some());
                    }
                    running = Some((name, done, total));
                }
                pkg::Job::Done(result) => checked = work.take().and_then(|w| finished(ui, w, result)),
                pkg::Job::None => work = None,
            }
        }
        // the add-on is installed by a window of its own: the lists are read again when it ends
        if repos.wants_codecs() && installing.is_none() {
            installing = codecs::start();
        }
        if installing.as_mut().is_some_and(|child| !matches!(child.try_wait(), Ok(None))) {
            installing = None;
            generation = None;
            repos.entered();
        }
        let g = pkg::generation();
        // the names of the repositories arrive later than the list: it is built again when they do
        let renamed = core::mem::replace(&mut names_shown, repos.names_seen) != repos.names_seen;
        if generation != Some(g) || renamed {
            generation = Some(g);
            apps = rows();
            known = pkg::languages();
            // where an app came from, if it was an added repository
            for row in apps.iter_mut().filter(|r| r.package) {
                if let Some(repo) = pkg::source(&row.app.id) {
                    row.source = repos.source(&repo);
                }
            }
        }
        ui.edge_to_edge();
        let busy = next.is_some() || checked.is_some() || work.is_some();
        if ui.tabs(&["Installed", "Available", "Repositories", "Languages", "Drivers"], &mut tab) {
            repos.entered();
            drivers.entered();
        }
        let top = TAB_H + BORDER;
        match tab {
            2 => repos.frame(ui, top),
            1 => repos.available(ui, top),
            LANGUAGES => {}
            DRIVERS => drivers.frame(ui, top),
            _ => {
                repos.follow(ui);
                repos.need_names();
                if repos.busy() {
                    ui.request_frame_in(METER_MS);
                }
            }
        }
        if tab == 0 {
            if let Some(i) = table(ui, &apps, busy, top, if running.is_some() { BORDER + METER_ROW_H } else { 0 }) {
                next = Some(Next::Remove(apps[i].app.clone()));
            }
            ui.status_bar(&match apps.len() {
                1 => String::from("1 app"),
                n => format!("{} apps", n),
            });
        }
        if tab == LANGUAGES {
            let foot = if running.is_some() { BORDER + METER_ROW_H } else { 0 };
            if let Some(asked) = languages(ui, &known, busy, top, foot) {
                next = Some(asked);
            }
            ui.status_bar(&match known.len() {
                1 => String::from("1 language"),
                n => format!("{} languages", n),
            });
        }
        if let (Some((name, done, total)), Some(w)) = (&running, &work) {
            let verb = match (w.checking, w.update) {
                (true, _) => "Checking",
                (false, Some(true)) => "Updating",
                (false, _) => "Installing",
            };
            let what = if name.is_empty() { file_name(&w.file) } else { name };
            meter(ui, &format!("{} {}", verb, what), *done, *total);
        }
        // a running job: draw it again soon. A question to open: do not wait for an event. Else look now and
        // then whether apps came or went.
        if work.is_some() {
            ui.request_frame_in(METER_MS);
        } else if next.is_some() || checked.is_some() {
            ui.request_frame();
        } else {
            ui.request_frame_in(LOOK_MS);
        }
    });
}

/// The three windows of the "Software dialogs" boards, one after the other.
#[cfg(feature = "design-sample")]
fn samples(ui: &mut Ui) {
    let mut browser = rows().swap_remove(0).app;
    (browser.id, browser.name, browser.version) = (String::from("lara"), String::from("Lara"), String::from("0.3.1"));
    browser.icon = pkg::icon("browser");
    ask_install(ui, &browser, None, None, || {});
    ask_remove(ui, &rows()[2].app, |_| {});
    failed(ui, "install", "Paint", "The signature is not valid.");
}

/// One program, three front ends: the windows, and the repository part of the `pkg` command and `devtools`, by the
/// name it is started as (the aliases of proc/exec.c). `--read` is the sandboxed reader of repository lists.
#[no_mangle]
pub unsafe extern "C" fn main(argc: c_int, argv: *const *const c_char) -> c_int {
    let args = sys::args(argc, argv);
    let words: Vec<&str> = args.iter().skip(1).map(String::as_str).collect();
    if words == ["--read"] || words == ["--read-drivers"] {
        return pkgcore::reader::main(words == ["--read-drivers"]);
    }
    match args.first().and_then(|a| a.rsplit('/').next()) {
        Some("pkg") => cli::main(false, &words),
        Some("devtools") => cli::main(true, &words),
        _ => {
            windows(args);
            0
        }
    }
}
