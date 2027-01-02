//! Software's windows of the codec add-on (docs/packages/codecs.md): the install, with its question, progress and failure,
//! and the question before a removal. The install is a process of its own, `software --codecs [<film name>]`, which
//! Video starts too: it ends with status 0 when the codecs are installed and 1 when not. The downloading and
//! unpacking is done by `pkgcore::codecs` in a thread; the kernel checks and installs what that prepared (`pkg`).

use crate::task::Task;
use crate::{answer, button_w, failed, question_of, write, QUESTION_W};
use pkgcore::{admin, codecs, pkg};
use alloc::format;
use alloc::string::String;
use meokit::appicon;
use meokit::gfx::{text_width, Font};
use meokit::process::{Child, Command};
use meokit::size;
use meokit::sys;
use meokit::theme::{self, BORDER, CTRL_H, METER_H};
use meokit::theme_tokens::{DS_APP_ICON_L as ICON_L, DS_DIALOG_PAD as PAD, DS_TITLE_H};
use meokit::ui::{self, fit_text, key, Ui};

/// The add-on in Software's lists: the id is reserved for the vendor, so no package can have it.
pub const ID: &str = "media-codecs";
pub const NAME: &str = "Media codecs";
/// What Source shows: the files are Debian's own.
pub const SOURCE: &str = "Debian";
/// Its icon, made from gui/appicons/mediacodecs.png: `python3 tools/c3pkg.py icon <that file> -o <this one>`.
pub const ICON: &[u8] = include_bytes!("mediacodecs.c3icon");
/// What the administrator is asked about (include/pkg.h).
const CONSENT: &str = "Media-codecs";

const WINDOW_H: i32 = 152 - DS_TITLE_H - 2 * BORDER;
/// The rows of the question in a window a player asked for, which has one more: the line that says why.
const WHY_STEP: i32 = 20;
/// The content of that window: its rows lie closer than in the plain question.
const WHY_WINDOW_H: i32 = 164 - DS_TITLE_H - 2 * BORDER;
const WHY: &str = "This video needs them to play.";
const TEXT_GAP: i32 = 12;
const TITLE_MID: i32 = 18;
const FIRST_MID: i32 = 40;
const LINE_STEP: i32 = 24;
/// Between the bar and the figures beside it.
const VALUE_GAP: i32 = 8;
const POLL_MS: u32 = 200;

/// The version without the date of the list: "9.1-3+20261225" is shown as "9.1-3".
pub fn shown_version(version: &str) -> &str {
    version.split('+').next().unwrap_or(version)
}

enum Step {
    Ask,
    /// The administrator's dialog and the kernel's "begin" come after a frame with disabled buttons.
    Approve,
    /// The download runs; it ends with the folder of the files.
    Fetch(Task<Result<String, String>>),
    /// The kernel checks and copies the files of this folder; it blocks, so a frame is shown first.
    Install(String),
    Failed(String),
}

/// Start the download, GStreamer's plugin too when the system has GStreamer.
fn fetch(gstreamer: bool) -> Step {
    match Task::start(move |m| codecs::fetch(gstreamer, &mut |done, total| m.report(done, total))) {
        Some(task) => Step::Fetch(task),
        None => Step::Failed(String::from("cannot start the download")),
    }
}

/// A few words for the reason the download ended with.
fn reason(why: &str) -> String {
    let network = ["resolve", "connect", "network", "timed out", "unreachable"];
    if network.iter().any(|w| why.contains(w)) { String::from("No network") } else { String::from(why) }
}

fn title(ui: &mut Ui, text: &str) -> i32 {
    let x = PAD + ICON_L + TEXT_GAP;
    let room = ui.width_available() - x - PAD;
    appicon::draw(ui.canvas(), PAD, PAD, ICON_L, Some(ICON), ID, NAME);
    write(ui, x, TITLE_MID, Font::Bold, &fit_text(Font::Bold, text, room), theme::fg());
    x
}

/// A lone Cancel at the lower right, plain: it is not what the window is for. True when pressed, also by Escape.
fn cancel(ui: &mut Ui, enabled: bool) -> bool {
    let mut pressed = false;
    ui.spacer(ui.height_available() - PAD - CTRL_H);
    ui.row_h(CTRL_H, |ui| {
        ui.spacer(ui.width_available() - PAD - button_w("Cancel"));
        pressed = ui.button_enabled("Cancel", enabled);
    });
    pressed || (enabled && ui.key_pressed().is_some_and(|k| k.code == key::ESC))
}

/// The window of an install. `film` is what a player could not play: with it the window says why it asks. Ends the
/// program.
pub fn run(film: Option<&str>) -> ! {
    let state = pkg::codecs();
    if !state.installed.is_empty() && state.installed == state.listed {
        sys::exit(0);
    }
    let asked_by_player = film.is_some_and(|f| !f.is_empty());
    let mut step = if state.listed.is_empty() {
        Step::Failed(String::from("not offered for this computer"))
    } else {
        Step::Ask
    };
    let mut installed = false;
    let mut shown_at = 0;
    let mut first = true;
    let height = if asked_by_player { WHY_WINDOW_H } else { WINDOW_H };
    ui::run_fixed("Software", QUESTION_W, height, |ui| {
        ui.edge_to_edge();
        let right = ui.width_available() - PAD;
        let mut next = None;
        match &mut step {
            Step::Ask | Step::Approve => {
                let waiting = matches!(step, Step::Approve);
                let x = title(ui, &format!("Install {NAME}?"));
                let (mut mid, step_h) =
                    if asked_by_player { (TITLE_MID + WHY_STEP, WHY_STEP) } else { (FIRST_MID, LINE_STEP) };
                if asked_by_player {
                    write(ui, x, mid, Font::Body, &fit_text(Font::Body, WHY, right - x), theme::text2());
                    mid += step_h;
                }
                let bytes = size::short(state.download);
                for (label, value, color) in [("Source", SOURCE, theme::fg()), ("Size", bytes.as_str(), theme::text2())] {
                    write(ui, x, mid, Font::Body, label, theme::fg());
                    write(ui, right - text_width(Font::Body, value), mid, Font::Body, value, color);
                    mid += step_h;
                }
                let action = if state.installed.is_empty() { "Install" } else { "Update" };
                match answer(ui, &["Cancel", action], false, !waiting, core::mem::take(&mut first)) {
                    Some(1) => {
                        next = Some(Step::Approve);
                        shown_at = ui.frames_shown();
                    }
                    Some(_) => ui.close(),
                    None => {}
                }
                if waiting && ui.frames_shown() > shown_at {
                    next = Some(match admin::ask("codecs-install", CONSENT) {
                        Ok(()) => match pkg::codecs_begin() {
                            Ok(()) => fetch(state.gstreamer()),
                            Err(e) => Step::Failed(e),
                        },
                        Err(admin::Answer::Cancelled) => Step::Ask,
                        Err(_) => Step::Failed(String::from(admin::REFUSED)),
                    });
                }
                if waiting {
                    ui.request_frame();
                }
            }
            Step::Fetch(task) => {
                let ended = task.take().map(|r| match r {
                    Ok(folder) => Step::Install(folder),
                    Err(why) => Step::Failed(reason(&why)),
                });
                let (done, total) = task.progress();
                let x = title(ui, &format!("Installing {NAME}"));
                let whole = size::short(total.max(state.download));
                let value = format!("{} / {}", size::short(done), whole);
                // the figures have the room of their widest, so the bar keeps its length while they count
                let value_w = text_width(Font::Body, &format!("1023K / {whole}"));
                let bar_w = right - x - value_w - VALUE_GAP;
                let filled = (bar_w as u64 * done / total.max(1)) as i32;
                ui.canvas().fill(x, FIRST_MID - METER_H / 2, bar_w, METER_H, theme::bar_bg());
                ui.canvas().fill(x, FIRST_MID - METER_H / 2, filled.clamp(0, bar_w), METER_H, theme::teal());
                write(ui, right - text_width(Font::Body, &value), FIRST_MID, Font::Body, &value, theme::text2());
                if cancel(ui, true) {
                    ui.close();
                }
                if ended.is_some() {
                    next = ended;
                    shown_at = ui.frames_shown();
                }
                ui.request_frame_in(POLL_MS);
            }
            Step::Install(folder) => {
                let x = title(ui, &format!("Installing {NAME}"));
                write(ui, x, FIRST_MID, Font::Body, "Checking the files...", theme::text2());
                cancel(ui, false);
                if ui.frames_shown() > shown_at {
                    next = Some(match pkg::codecs_commit(folder) {
                        Ok(()) => {
                            installed = true;
                            codecs::clean();
                            ui.close();
                            Step::Ask
                        }
                        Err(e) => Step::Failed(e),
                    });
                    first = true;
                }
                ui.request_frame();
            }
            Step::Failed(why) => {
                let x = title(ui, &format!("Could not install {NAME}"));
                write(ui, x, FIRST_MID, Font::Body, &fit_text(Font::Body, why, right - x), theme::text2());
                let again = !state.listed.is_empty();
                let buttons: &[&str] = if again { &["Cancel", "Try again"] } else { &["OK"] };
                match answer(ui, buttons, false, true, core::mem::take(&mut first)) {
                    Some(1) => {
                        next = Some(Step::Ask);
                        first = true;
                    }
                    Some(_) => ui.close(),
                    None => {}
                }
            }
        }
        if let Some(next) = next {
            step = next;
            ui.request_frame();
        }
    });
    drop(step);                                 // a download that runs stops at its next piece
    sys::exit(if installed { 0 } else { 1 })
}

/// Ask whether to remove the add-on, and remove it if an administrator agrees.
pub fn remove(ui: &mut Ui) {
    let mut result = Ok(());
    let body = |ui: &mut Ui, _| {
        let x = title(ui, &format!("Remove {NAME}?"));
        write(ui, x, FIRST_MID, Font::Body, "Some videos will not play.", theme::text2());
    };
    question_of(ui, "Software", WINDOW_H, &["Cancel", "Remove"], true, true, body, || {
        result = match admin::ask("codecs-remove", CONSENT) {
            Ok(()) => pkg::codecs_remove(),
            Err(admin::Answer::Cancelled) => Ok(()),
            Err(_) => Err(String::from(admin::REFUSED)),
        };
        codecs::clean();
    });
    if let Err(e) = result {
        failed(ui, "remove", NAME, &e);
    }
}

/// The install window as a program of its own, for Software's lists.
pub fn start() -> Option<Child> {
    Command::new("software").args(["--codecs"]).spawn().ok()
}
