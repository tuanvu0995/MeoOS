//! "Can't play <name>": a small window with the reason and OK.

use alloc::format;
use alloc::string::String;
use meokit::gfx::{font_height, text_width, Font};
use meokit::ui::{self, fit_text, key, theme, Ui};

/// What cannot be done with a file.
pub enum Refused {
    /// The film cannot be played; the codec that is missing, if that is why.
    Film { name: String, codec: Option<&'static str> },
    /// The subtitle file cannot be added, with the reason as a sentence.
    Subtitles { name: String, reason: String },
}

const TITLE: &str = "Video";
/// The content of the design's 360 x 120 window.
const SIZE: (i32, i32) = (360, 94);
const PAD: i32 = 8;
/// The middle of each line, from the top of the content.
const NAME_MID: i32 = 18;
const REASON_MID: i32 = 42;

pub fn show(refused: &Refused) {
    let mut first = true;
    // fixed in size, as the shared dialogs are: there is nothing to make larger
    ui::run_fixed(TITLE, SIZE.0, SIZE.1, |ui| frame(ui, refused, &mut first));
}

fn frame(ui: &mut Ui, refused: &Refused, first: &mut bool) {
    ui.menubar(TITLE, &[]);
    ui.edge_to_edge();
    let room = ui.w - 2 * PAD;
    let (what, reason) = match refused {
        Refused::Film { name, codec } => {
            let reason = codec.map_or_else(
                || String::from("This format is not supported."),
                |codec| format!("It needs the {codec} codec."),
            );
            (format!("Can't play {name}"), reason)
        }
        Refused::Subtitles { name, reason } => (format!("Can't open {name}"), reason.clone()),
    };
    let what = fit_text(Font::Bold, &what, room);
    let reason = fit_text(Font::Body, &reason, room);
    let canvas = ui.canvas();
    canvas.text(Font::Bold, PAD, NAME_MID - font_height(Font::Bold) / 2, &what, theme::fg());
    canvas.text(Font::Body, PAD, REASON_MID - font_height(Font::Body) / 2, &reason, theme::text2());
    let width = text_width(Font::Small, "OK") + 2 * (theme::BTN_PAD + theme::BORDER);
    ui.spacer(ui.height_available() - PAD - theme::CTRL_H);
    ui.row(|ui| {
        ui.spacer(ui.width_available() - PAD - width);
        if core::mem::take(first) {
            ui.focus_next();
        }
        if ui.primary_button("OK") {
            ui.close();
        }
    });
    if matches!(ui.key_pressed(), Some(k) if k.code == key::ESC) {
        ui.close();
    }
}
