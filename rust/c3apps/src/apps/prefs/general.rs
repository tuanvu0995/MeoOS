//! General: the computer's name, and reset, restart and shut down.
use meokit::fs;
use meokit::settings;
use meokit::ui::Ui;
use meokit::ui_extra::ButtonKind;
use alloc::format;
use alloc::string::String;

const HOSTNAME_FILE: &str = "/etc/hostname";
/// Longest computer name kept, in bytes (one DNS label).
const HOSTNAME_MAX: usize = 63;

pub struct State {
    name: String,
    /// Why what stands in the name field is not saved, empty while it is.
    error: &'static str,
    confirm_reset: bool,
}

impl State {
    pub fn new() -> State {
        let name = fs::read_to_string(HOSTNAME_FILE).map(|t| String::from(t.trim())).unwrap_or_default();
        State { name, error: "", confirm_reset: false }
    }
}

/// Replace the name file in one step, on stable storage when this returns (fs::save): a failure leaves the old
/// name, never half of a new one.
fn save_name(name: &str) -> fs::Result<()> {
    fs::save(HOSTNAME_FILE, format!("{}\n", name).as_bytes())
}

/// Letters, digits and '-' only: what every program that reads the name accepts.
fn valid_name(n: &str) -> bool {
    !n.is_empty() && n.len() <= HOSTNAME_MAX && n.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-')
}

pub fn page(ui: &mut Ui, st: &mut State) {
    ui.section("Device", Ui::group_height(1), |ui| {
        ui.label_row("Computer name", |ui| {
            if !st.error.is_empty() {
                ui.mark_error();
            }
            // saved as soon as it is a valid name; only root may write /etc
            if ui.text_input(&mut st.name).0 {
                st.error = if !valid_name(&st.name) {
                    "Invalid name"
                } else if save_name(&st.name).is_err() {
                    "Name not saved"
                } else {
                    ""
                };
                ui.request_frame();
            }
        });
    });
    let buttons = [("Reset all settings", ButtonKind::Danger, true), ("Restart", ButtonKind::Normal, true), ("Shut down", ButtonKind::Danger, true)];
    match ui.footer_row(st.error, &buttons) {
        Some(0) => st.confirm_reset = true,
        Some(1) => settings::power_request(true),
        Some(2) => settings::power_request(false),
        _ => {}
    }
}

/// The dialog of the page; call after the page layout so that it covers it.
pub fn overlay(ui: &mut Ui, st: &mut State) {
    if !st.confirm_reset {
        return;
    }
    match ui.dialog_danger("Reset all settings?", "Appearance, clock and other settings return to defaults.", &["Cancel", "Reset"]) {
        Some(1) => {
            settings::reset();
            st.confirm_reset = false;
        }
        Some(_) => st.confirm_reset = false,
        None => {}
    }
}
