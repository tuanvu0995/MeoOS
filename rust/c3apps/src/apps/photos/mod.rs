//! Photos: shows the pictures of a folder one at a time (previous, next, zoom, rotate) and edits them
//! (crop, resize, draw, adjust, turn and flip, with undo). Usage: `photos [--edit] [path]`.
//!
//! The logic of folder order, zoom, cropping, undo and saving is in `rust/photos-core`, the pixels are
//! `rust/c3pixel`'s; these modules draw the window and turn events into calls (docs/apps/images.md):
//! `viewer` and `editor` are the two faces of the window, `dialogs` the questions, `file` reads and writes,
//! `info` is the column about the picture, `canvas` caches the pixels on screen, `lettering` turns text into pixels, `start` is the window of a start
//! without a file.
mod canvas;
mod dialogs;
mod editor;
mod file;
mod info;
mod lettering;
mod print;
mod start;
mod viewer;

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use photos_core::folder::Folder;
use meokit::fs;
use meokit::ui::{self, Ui};

/// The window's size: the design's 900 x 662 frame without its title bar and border.
const WIDTH: i32 = 900;
const HEIGHT: i32 = 637;
/// The narrowest and lowest the window can be dragged to: the widest toolbar (Adjust) still fits.
const MIN_WIDTH: i32 = 808;
const MIN_HEIGHT: i32 = 360;

enum Mode {
    View,
    Edit(alloc::boxed::Box<editor::Editor>),
}

struct App {
    /// The folder that is shown and the pictures in it.
    dir: String,
    folder: Folder,
    view: viewer::Viewer,
    mode: Mode,
    /// Edit mode was asked for on the command line; it starts once the file is read.
    edit_wanted: bool,
    /// A message to show once the window behind it is up to date: (title, line, frames shown when set).
    error: Option<(String, String, u32)>,
    title: String,
}

impl App {
    fn new(path: &str, edit: bool) -> App {
        let dir = fs::parent(path);
        let name = fs::file_name(path);
        App {
            folder: Folder::new(file::names(&dir), name),
            dir,
            view: viewer::Viewer::new(),
            mode: Mode::View,
            edit_wanted: edit,
            error: None,
            title: String::new(),
        }
    }

    /// Another start of the app asked for `path`: show it and its folder, after asking about an edit that is
    /// not saved. The picture that is being edited stays as it is.
    fn open(&mut self, ui: &mut Ui, path: &str, edit: bool) {
        if matches!(self.mode, Mode::Edit(_)) && self.path().as_deref() == Some(path) {
            return;
        }
        if !self.may_leave(ui) {
            return;
        }
        self.dir = fs::parent(path);
        self.folder = Folder::new(file::names(&self.dir), fs::file_name(path));
        // `end_edit` also drops what was read of the old file
        self.end_edit(ui);
        self.view.close_questions();
        self.edit_wanted = edit;
        self.error = None;
    }

    /// The file on screen; None when the folder has no picture left.
    fn path(&self) -> Option<String> {
        self.folder.current().map(|n| fs::join(&self.dir, n))
    }

    fn name(&self) -> String {
        String::from(self.folder.current().unwrap_or(""))
    }

    /// Show `text` under `title` in a dialog when this frame is on screen.
    fn fail(&mut self, ui: &mut Ui, title: String, text: String) {
        self.error = Some((title, text, ui.frames_shown()));
        ui.request_frame();
    }

    fn start_edit(&mut self, ui: &mut Ui) {
        let Some(path) = self.path() else { return };
        match editor::Editor::open(&path, &self.view.turns) {
            Ok(e) => {
                ui.blur();
                self.mode = Mode::Edit(alloc::boxed::Box::new(e));
            }
            Err(text) => {
                let title = format!("Can't edit {}", self.name());
                self.fail(ui, title, text);
            }
        }
        ui.request_frame();
    }

    /// Back to the viewer, with the file as it is on disk.
    fn end_edit(&mut self, ui: &mut Ui) {
        ui.blur();
        self.mode = Mode::View;
        self.view.reload();
        ui.request_frame();
    }

    fn update_title(&mut self, ui: &mut Ui) {
        let name = self.folder.current().unwrap_or("Photos");
        let dirty = matches!(&self.mode, Mode::Edit(e) if e.dirty());
        let title = format!("{}{}", name, if dirty { " *" } else { "" });
        if title != self.title {
            ui.set_title(&title);
            self.title = title;
        }
    }

    fn frame(&mut self, ui: &mut Ui) {
        ui.intercept_close(true);
        match self.mode {
            Mode::View => ui.menubar("Photos", &[self.view.view_menu()]),
            Mode::Edit(_) => ui.menubar("Photos", &[]),
        }
        ui.min_size(MIN_WIDTH, MIN_HEIGHT);
        self.update_title(ui);
        ui.edge_to_edge();
        match self.mode {
            Mode::View => viewer::frame(self, ui),
            Mode::Edit(_) => editor::frame(self, ui),
        }
        if ui.close_requested() && self.may_leave(ui) {
            ui.close();
        }
        // the system has already brought the window forward
        if let Some((Some(path), edit)) = ui.open_requested_args().map(|a| request(&a)) {
            self.open(ui, &path, edit);
        }
        self.update_title(ui);
        if let Some((_, _, stamp)) = self.error {
            if ui.frames_shown() > stamp {
                if let Some((title, text, _)) = self.error.take() {
                    dialogs::error(ui, &title, &text);
                    ui.request_frame();
                }
            } else {
                ui.request_frame();
            }
        }
    }

    /// Ask about changes that are not saved. True when the edit may be dropped now.
    fn may_leave(&mut self, ui: &mut Ui) -> bool {
        let name = self.name();
        let Mode::Edit(e) = &mut self.mode else { return true };
        if !e.dirty() {
            return true;
        }
        match dialogs::ask_save(ui, &name) {
            dialogs::Answer::Cancel => false,
            dialogs::Answer::Discard => true,
            dialogs::Answer::Save => editor::save(self, ui),
        }
    }
}

/// The arguments of a start, without the program's name: the file, and whether `--edit` was given.
fn request(args: &[String]) -> (Option<String>, bool) {
    let mut edit = false;
    let mut path = None;
    for a in args.iter().filter(|a| !a.is_empty()) {
        if a == "--edit" {
            edit = true;
        } else {
            path = Some(if a.starts_with('/') { a.clone() } else { fs::join("/", a) });
        }
    }
    (path, edit)
}

pub fn main(args: Vec<String>) {
    let (path, mut edit) = request(args.get(1..).unwrap_or(&[]));
    let chosen = path.or_else(|| {
        let (path, asked_edit) = start::choose()?;
        edit |= asked_edit;
        Some(path)
    });
    let Some(path) = chosen else { return };
    let mut app = App::new(&path, edit);
    ui::run("Photos", WIDTH, HEIGHT, |ui| app.frame(ui));
}
