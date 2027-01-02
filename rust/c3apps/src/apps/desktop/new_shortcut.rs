//! "New > Shortcut...": the window that asks what the shortcut opens and what it is called
//! (docs/ui/desktop.md).

use super::{dialogs, shortcuts, Desk};
use crate::desktop::shortcut::Target;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::gfx::Font;
use meokit::ui::{key, theme, Ui};
use meokit::{fs, win};

/// The window's client size.
const W: i32 = 360;
const H: i32 = 158;
const PAD: i32 = 8;
/// Between the rows.
const ROW_GAP: i32 = 2;

/// The name a shortcut gets when the user has not typed one.
fn suggested(app: Option<&str>, path: &str) -> String {
    match app {
        Some(name) => String::from(name),
        None => String::from(fs::file_name(path.trim_end_matches('/'))),
    }
}

/// Ask, and make the shortcut that was asked for.
pub fn run(d: &mut Desk, ui: &mut Ui) {
    let apps = shortcuts::apps();
    let names: Vec<&str> = apps.iter().map(|a| a.name.as_str()).collect();
    let (mut kind, mut app, mut path) = (0usize, 0usize, fs::join(&d.home, ""));
    let mut name = suggested(names.first().copied(), "");
    let mut typed = false;
    let mut error = String::new();
    let mut made: Option<(String, Target)> = None;
    let mut first = true;
    let opts = win::Opts { title: "Desktop", pos: Some(dialogs::centred(d.screen, W, H)), size: (W, H), flags: win::NO_CHIP };
    ui.run_over_with(&opts, |ui| {
        ui.row_gap(ROW_GAP);
        ui.canvas().text(Font::Bold, PAD, PAD, "New shortcut", theme::fg());
        ui.spacer(theme::ROW_H);
        let mut changed = ui.segmented_row("Opens", &["App", "File or folder"], &mut kind);
        if kind == 0 {
            ui.label_row("App", |ui| changed |= ui.dropdown(&names, &mut app));
        } else {
            ui.label_row("Path", |ui| changed |= ui.text_input(&mut path).0);
        }
        if changed {
            error.clear();
            if !typed {
                name = suggested((kind == 0).then(|| names.get(app).copied()).flatten(), &path);
            }
        }
        let mut entered = false;
        ui.label_row("Name", |ui| {
            if core::mem::take(&mut first) {
                ui.focus_next();
            }
            let (edited, enter) = ui.text_input(&mut name);
            typed |= edited;
            entered = enter;
        });
        ui.canvas().text(Font::Small, PAD, H - PAD - theme::CTRL_H - theme::ROW_H, &error, theme::red());
        ui.spacer(ui.height_available() - theme::CTRL_H - 2);
        let (mut cancel, mut create) = (false, false);
        ui.row_h(theme::CTRL_H, |ui| {
            ui.push_right(ui.button_width("Cancel") + theme::ROW_GAP + ui.button_width("Create"));
            cancel = ui.button("Cancel");
            create = ui.primary_button("Create");
        });
        if create || entered {
            let target = match kind {
                0 => apps.get(app).map(|a| Target::App(a.id.clone())),
                _ => fs::metadata(&path).is_ok().then(|| Target::Path(trimmed(&path))),
            };
            match target {
                None => error = String::from("There is no file or folder at that path"),
                Some(_) if name.trim().is_empty() => error = String::from("The name is empty"),
                Some(t) => {
                    made = Some((name.clone(), t));
                    ui.close();
                }
            }
        }
        if cancel || matches!(ui.key_pressed(), Some(k) if k.code == key::ESC) {
            ui.close();
        }
    });
    if let Some((name, target)) = made {
        if let Err(m) = shortcuts::create(d, &name, &target) {
            super::actions::tell(d, m);
        }
    }
}

/// A folder's path without a "/" at its end (the root keeps its own).
fn trimmed(path: &str) -> String {
    let cut = path.trim_end_matches('/');
    String::from(if cut.is_empty() { "/" } else { cut })
}
