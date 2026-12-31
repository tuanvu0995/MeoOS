//! The window of a start without a file: one button, "Open...". It asks with the chooser every app shares.

use alloc::string::String;
use meokit::ui::{self, theme, Ui};

/// The size of the window.
const WIDTH: i32 = 184;
const HEIGHT: i32 = 231;

/// Show the window; `pressed` is called in every frame with whether the button was pressed.
fn window(mut pressed: impl FnMut(&mut Ui, bool)) {
    ui::run("Photos", WIDTH, HEIGHT, |ui| {
        ui.menubar("Photos", &[]);
        let x = (ui.width_available() - ui::text_button_width("Open...")) / 2;
        ui.edge_to_edge();
        ui.spacer((ui.height_available() - theme::CTRL_H) / 2);
        let mut hit = false;
        ui.row(|ui| {
            ui.spacer(x + theme::PAD_X);
            hit = ui.primary_button("Open...");
        });
        pressed(ui, hit);
    });
}

/// Returns the chosen path and whether it is to be edited, or None when the window was closed without one.
/// A start of the app with a file, while this window is open, chooses that file.
pub fn choose() -> Option<(String, bool)> {
    use meokit::chooser::{self, Answer, Filter};

    let mut chooser = None;
    let mut chosen = None;
    window(|ui, pressed| {
        if let Some((Some(path), edit)) = ui.open_requested_args().map(|a| super::request(&a)) {
            chosen = Some((path, edit));
            ui.close();
        }
        if pressed && chooser.is_none() {
            match chooser::choose_open(ui, Filter::Pictures, "") {
                Ok(c) => chooser = Some(c),
                Err(_) => super::dialogs::error(ui, "Can't choose a file", "The file chooser could not be started."),
            }
        }
        match chooser.as_mut().and_then(|c| c.poll(ui)) {
            Some(Answer::Chosen(choice)) => {
                chosen = Some((String::from(choice.path()), false));
                ui.close();
            }
            Some(Answer::Cancelled) => {
                chooser = None;
                ui.request_frame();
            }
            None => {}
        }
    });
    chosen
}
