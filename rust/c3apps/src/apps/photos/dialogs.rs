//! The questions of the app. Each is a small window of its own over the main one (`Ui::run_over`) and
//! returns when it is answered.

use super::file;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use photos_core::save::{self, Format};
use meokit::fs;
use meokit::gfx::{font_height, Font};
use meokit::sandbox;
use meokit::ui::{self, key, theme, Ui};

/// Window sizes, from the design's frames without title bar and border.
const WIDTH: i32 = 360;
const ASK_HEIGHT: i32 = 67;
const ERROR_HEIGHT: i32 = 91;
const SAVE_WIDTH: i32 = 392;
const SAVE_HEIGHT: i32 = 179;
/// Padding of a dialog window, and the gap between its lines.
const PAD: i32 = theme::SP4;
const GAP: i32 = theme::SP2;
/// Height of a line of text and of a form row.
const LINE: i32 = 20;
/// Width of the controls of the "Save as" form.
const CONTROL: i32 = 232;
/// The choices of its "Format" control.
const FORMATS: [&str; 2] = ["JPEG", "PNG"];

/// A line of text at the padding, `LINE` high.
fn line(ui: &mut Ui, font: Font, text: &str, color: meokit::gfx::Color) {
    let r = ui.place(ui.width_available(), LINE);
    let shown = ui::fit_text(font, text, r.w - 2 * PAD);
    ui.canvas().text(font, r.x + PAD, r.y + (r.h - font_height(font)) / 2, &shown, color);
}

/// The buttons at the bottom right; the last one is the main one. Returns the pressed one. Esc presses
/// `cancel`, and `focus` is the button Enter presses when the window opens.
fn buttons(ui: &mut Ui, labels: &[&str], cancel: usize, focus: usize) -> Option<usize> {
    let mut pressed = None;
    if matches!(ui.key_pressed(), Some(k) if k.plain() && k.code == key::ESC) {
        pressed = Some(cancel);
    }
    let width: i32 = labels.iter().map(|l| ui::text_button_width(l) + theme::ROW_GAP).sum::<i32>() - theme::ROW_GAP;
    ui.spacer((ui.height_available() - theme::CTRL_H - PAD).max(0));
    let first = ui.frames_shown() == 0;
    ui.row(|ui| {
        ui.push_right(width + PAD);
        for (i, label) in labels.iter().enumerate() {
            if first && i == focus {
                ui.focus_next();
            }
            let hit = if i + 1 == labels.len() { ui.primary_button(label) } else { ui.button(label) };
            if hit {
                pressed = Some(i);
            }
        }
    });
    pressed
}

fn open(ui: &mut Ui) {
    ui.menubar("Photos", &[]);
    ui.edge_to_edge();
    ui.spacer(PAD);
}

/// "Can't open x" and why.
pub fn error(over: &mut Ui, title: &str, text: &str) {
    over.run_over("Photos", WIDTH, ERROR_HEIGHT, |ui| {
        open(ui);
        line(ui, Font::Bold, title, theme::fg());
        ui.spacer(GAP);
        line(ui, Font::Body, text, theme::text2());
        if buttons(ui, &["OK"], 0, 0).is_some() {
            ui.close();
        }
    });
}

#[derive(Clone, Copy, PartialEq)]
pub enum Answer {
    Discard,
    Cancel,
    Save,
}

pub fn ask_save(over: &mut Ui, name: &str) -> Answer {
    let mut answer = Answer::Cancel;
    let question = format!("Save changes to {}?", name);
    over.run_over("Photos", WIDTH, ASK_HEIGHT, |ui| {
        open(ui);
        line(ui, Font::Bold, &question, theme::fg());
        if let Some(i) = buttons(ui, &["Don't save", "Cancel", "Save"], 1, 2) {
            answer = [Answer::Discard, Answer::Cancel, Answer::Save][i];
            ui.close();
        }
    });
    answer
}

/// Before a file that is not the opened one is replaced. Enter keeps the file.
fn ask_replace(over: &mut Ui, name: &str) -> bool {
    let mut replace = false;
    let question = format!("Replace {}?", name);
    over.run_over("Photos", WIDTH, ASK_HEIGHT, |ui| {
        open(ui);
        line(ui, Font::Bold, &question, theme::fg());
        if let Some(i) = buttons(ui, &["Cancel", "Replace"], 0, 0) {
            replace = i == 1;
            ui.close();
        }
    });
    replace
}

/// What "Save as" was answered with.
pub struct Target {
    pub path: String,
    pub format: Format,
    pub quality: u8,
}

/// The folders "Save as" offers: the picture's own first, then the usual ones of the home folder.
fn folders(own: &str) -> Vec<(String, String)> {
    let mut list = Vec::new();
    let home = sandbox::home_dir();
    let of_home = ["Pictures", "Documents", "Downloads"].map(|n| fs::join(&home, n));
    let candidates = [own, &of_home[0], &of_home[1], &of_home[2], &home];
    for path in candidates {
        if fs::stat(path).map(|s| s.1).unwrap_or(false) && !list.iter().any(|(p, _): &(String, String)| p == path) {
            let name = if path == home.as_str() { "Home" } else if path == "/" { "/" } else { fs::file_name(path) };
            list.push((String::from(path), String::from(name)));
        }
    }
    list
}

/// Ask for name, folder, format and quality. `name` is the opened file's.
pub fn save_as(over: &mut Ui, dir: &str, name: &str) -> Option<Target> {
    let folders = folders(dir);
    let names: Vec<&str> = folders.iter().map(|f| f.1.as_str()).collect();
    let mut format = Format::of_name(name).unwrap_or(Format::Png);
    let proposed = save::copy_name(name, format, |n| fs::exists(&fs::join(dir, n)));
    let mut typed = String::from(proposed.rsplit_once('.').map_or(proposed.as_str(), |p| p.0));
    let mut folder = 0;
    let mut quality = i32::from(save::QUALITY);
    let mut error = "";
    let mut result = None;
    over.run_over("Photos", SAVE_WIDTH, SAVE_HEIGHT, |ui| {
        open(ui);
        line(ui, Font::Bold, "Save as", theme::fg());
        // every control starts where the fields do, unless `width` is narrower: it then ends where they end
        let row = |ui: &mut Ui, label: &str, width: i32, control: &mut dyn FnMut(&mut Ui)| {
            ui.spacer(GAP);
            ui.row_h(theme::ROW_H, |ui| {
                ui.spacer(PAD);
                ui.label(label);
                ui.push_right(width + PAD);
                control(ui);
            });
        };
        let mut enter = false;
        row(ui, "Name", CONTROL, &mut |ui| {
            if ui.frames_shown() == 0 {
                ui.autofocus();
            }
            enter = ui.text_input_w(&mut typed, CONTROL).1;
        });
        row(ui, "Folder", CONTROL, &mut |ui| {
            ui.dropdown_w(&names, &mut folder, CONTROL);
        });
        let mut chosen = usize::from(format == Format::Png);
        row(ui, "Format", ui::segmented_width(&FORMATS), &mut |ui| {
            ui.segmented(&FORMATS, &mut chosen);
        });
        format = if chosen == 0 { Format::Jpeg } else { Format::Png };
        if format == Format::Jpeg {
            let text = format!("{}%", quality);
            row(ui, "Quality", CONTROL, &mut |ui| {
                ui.range_slider(&mut quality, 1, 100, 136, &text, 48);
            });
        }
        if !error.is_empty() {
            ui.set_title(error);
        }
        let pressed = buttons(ui, &["Cancel", "Save"], 0, usize::MAX);
        if pressed == Some(0) {
            ui.close();
        } else if pressed == Some(1) || enter {
            let base = typed.trim();
            let file = format!("{}.{}", base, format.ending());
            if base.is_empty() || base.contains('/') || base.starts_with('.') || file.len() >= fs::NAME_MAX {
                error = "Not a file name";
                ui.request_frame();
                return;
            }
            let path = fs::join(&folders[folder].0, &file);
            if path.len() >= fs::PATH_MAX {
                error = "The path is too long";
                ui.request_frame();
                return;
            }
            if !fs::exists(&path) || ask_replace(ui, &file) {
                result = Some(Target { path, format, quality: quality.clamp(1, 100) as u8 });
                ui.close();
            }
        }
    });
    result
}

/// Write the picture to the target, saying why when it fails.
pub fn write(over: &mut Ui, target: &Target, picture: &c3pixel::Picture, exif: &c3pixel::exif::Exif) -> bool {
    match file::save(&target.path, picture, target.format, target.quality, exif) {
        Ok(()) => true,
        Err(text) => {
            error(over, &format!("Can't save {}", fs::file_name(&target.path)), &text);
            false
        }
    }
}
