//! The front part's window: empty with "Open...", and the system's Open window over it (`meokit::chooser`).

use crate::view::EDGE;
use alloc::string::String;
use meokit::chooser::{self, Answer, Chooser, Filter};
use meokit::gfx::{text_width, Font};
use meokit::ui::{self, theme, Menu, Ui};

/// The content of the design's window without a film.
const EMPTY: (i32, i32) = (608, 298);
/// The content of the window that only carries the Open window: small, so that it lies wholly under that one and the
/// film behind stays in sight.
const CARRIER: (i32, i32) = (360, 94);

/// What the Open window lists besides "All files".
pub const FILMS: Filter = Filter::Only("Videos", "webm,mkv,mp4,mov,m4v");
pub const SUBTITLES: Filter = Filter::Only("Subtitles", "srt,vtt");

struct Window<'a> {
    folder: &'a str,
    filter: Filter,
    /// Without a film the window stays when the Open window is closed.
    stays: bool,
    /// The Open window is wanted and not there yet.
    wanted: bool,
    chooser: Option<Chooser>,
    chosen: Option<String>,
}

/// Ask for a file, starting in `folder` ("" for the user's documents). With `stays` this is the window without a film:
/// it starts with its button and stays until a file is chosen or it is closed. Without, it is there only to carry the
/// Open window, which needs a window of its asker under it.
pub fn ask(folder: &str, filter: Filter, stays: bool) -> Option<String> {
    let mut window = Window { folder, filter, stays, wanted: !stays, chooser: None, chosen: None };
    let (w, h) = if stays { (EMPTY.0 + 2 * EDGE, EMPTY.1) } else { CARRIER };
    ui::run("Video", w, h, |ui| window.frame(ui));
    window.chosen
}

impl Window<'_> {
    fn frame(&mut self, ui: &mut Ui) {
        // the window that only carries the Open window has no menus
        let menus = [Menu::new("File").item("Open...", "Ctrl+O")];
        ui.menubar("Video", if self.stays { &menus } else { &[] });
        ui.edge_to_edge();
        if self.stays {
            if self.chooser.is_none() && ui.menu_item("File/Open...") {
                self.wanted = true;
            }
            let label = "Open...";
            let width = text_width(Font::Small, label) + 2 * (theme::BTN_PAD + theme::BORDER);
            ui.spacer((ui.h - theme::CTRL_H + 1) / 2);
            ui.row(|ui| {
                ui.spacer((ui.w - width) / 2);
                if ui.primary_button(label) {
                    self.wanted = true;
                }
            });
        }
        if ui.ctrl_key('w') {
            ui.request_close();
        }
        if self.wanted && self.chooser.is_none() {
            // this window must be on the screen before another one can stand over it
            if ui.frames_shown() == 0 {
                return ui.request_frame();
            }
            self.wanted = false;
            self.chooser = chooser::choose_open(ui, self.filter, self.folder).ok();
            if self.chooser.is_none() && !self.stays {
                ui.close();
            }
        }
        match self.chooser.as_mut().and_then(|c| c.poll(ui)) {
            None => {}
            Some(Answer::Chosen(choice)) => {
                self.chooser = None;
                self.chosen = Some(String::from(choice.path()));
                ui.close();
            }
            Some(Answer::Cancelled) => {
                self.chooser = None;
                if !self.stays {
                    ui.close();
                }
            }
        }
    }
}
