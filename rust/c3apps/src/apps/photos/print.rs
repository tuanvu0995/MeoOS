//! Printing the shown picture: one page, read at full size and turned as it is shown.

use super::file;
use alloc::string::String;
use alloc::vec::Vec;
use c3pixel::orient::{self, Orientation};
use c3pixel::resample;
use c3pixel::Picture;
use meokit::fs;
use meokit::ui::Ui;

struct Page {
    path: String,
    picture: Picture,
}

impl printkit::Source for Page {
    fn name(&self) -> &str {
        fs::file_name(&self.path)
    }

    fn pages(&self) -> usize {
        1
    }

    fn folder(&self) -> String {
        fs::parent(&self.path)
    }

    /// A pixel of the picture is one of 96 to the inch.
    fn size(&self, _: usize) -> (u32, u32) {
        let cpt = |px: usize| (px.min(1 << 20) as u32).saturating_mul(75);
        (cpt(self.picture.width()), cpt(self.picture.height()))
    }

    fn render(&mut self, _: usize, width: u32, height: u32) -> Option<Vec<u32>> {
        let scaled = resample::resize(&self.picture, width, height).ok()?;
        Some(scaled.flatten(0x00FF_FFFF).pixels().to_vec())
    }
}

/// The Print dialog for the picture at `path`, turned by `turns`. The error says why it can't be read.
pub fn print(ui: &mut Ui, path: &str, turns: &[Orientation], frame: usize) -> Result<(), String> {
    let mut loaded = file::load(path, file::Need::Full)?;
    let at = frame.min(loaded.frames.len().saturating_sub(1));
    let mut picture = loaded.frames.swap_remove(at).0;
    for &o in turns {
        picture.image = orient::apply(&picture.image, o).map_err(file::message)?;
    }
    printkit::dialog::print(ui, "Photos", &mut Page { path: String::from(path), picture });
    ui.request_frame();
    Ok(())
}
