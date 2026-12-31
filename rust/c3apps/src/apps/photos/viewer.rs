//! The viewing face of the window: one picture, the toolbar over it and the status bar under it.

use super::canvas::Canvas;
use crate::realpx;
use super::{dialogs, file, info, App, Mode, HEIGHT, WIDTH};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use c3pixel::adjust::Adjust;
use c3pixel::orient::{self, Orientation};
use c3pixel::Picture;
use photos_core::view::{percent, View, Zoom};
use meokit::{fs, println, sys};
use meokit::ui::{self, key, theme, Menu, Rect, Ui};

pub struct Viewer {
    pub loaded: Option<file::Loaded>,
    /// The file is to be read in the next frame.
    stale: bool,
    /// The Info column is on.
    info: bool,
    /// The turns made with the rotate buttons; they are not in the file.
    pub turns: Vec<Orientation>,
    view: Option<View>,
    canvas: Canvas,
    generation: u32,
    /// The size of the place for the picture, in real pixels: the view and what is read are in them.
    area: (u32, u32),
    /// Where a drag was last.
    drag: (i32, i32),
    /// A read at a larger size failed once: do not try again for this file.
    small_only: bool,
    menu: Option<(i32, i32)>,
    renaming: Option<(String, String)>,
    /// Frame of an animation and the time it is left.
    frame: usize,
    next_at: u32,
    /// The picture was just read: the log line is due once it has been scaled for the screen.
    unreported: bool,
}

impl Viewer {
    pub fn new() -> Viewer {
        Viewer {
            loaded: None,
            stale: true,
            info: false,
            turns: Vec::new(),
            view: None,
            canvas: Canvas::default(),
            generation: 0,
            area: (WIDTH as u32, (HEIGHT - theme::TOOLBAR_H - theme::BORDER - theme::STATUS_BAR_H) as u32),
            drag: (0, 0),
            small_only: false,
            menu: None,
            renaming: None,
            frame: 0,
            next_at: 0,
            unreported: false,
        }
    }

    /// The View menu of the top bar.
    pub fn view_menu(&self) -> Menu {
        Menu::new("View").check("Info", "Ctrl+I", self.info).enabled(self.loaded.is_some())
    }

    /// Read the current file again in the next frame.
    pub fn reload(&mut self) {
        self.loaded = None;
        self.view = None;
        self.turns.clear();
        self.small_only = false;
        self.frame = 0;
        self.stale = true;
    }

    /// Drop the menu and the "Rename" prompt: they belong to the file that was shown.
    pub fn close_questions(&mut self) {
        self.menu = None;
        self.renaming = None;
    }

    fn picture(&self) -> Option<&Picture> {
        let l = self.loaded.as_ref()?;
        l.frames.get(self.frame).or(l.frames.first()).map(|f| &f.0)
    }

    fn turn(&mut self, o: Orientation) {
        let Some(l) = &mut self.loaded else { return };
        for (picture, _) in &mut l.frames {
            match orient::apply(&picture.image, o) {
                Ok(image) => picture.image = image,
                Err(_) => return,
            }
        }
        l.full = o.size(l.full.0, l.full.1);
        self.turns.push(o);
        self.view = None;
        self.generation = self.generation.wrapping_add(1);
    }

    /// The zoom or the window went past what was decoded: read the file again, large enough to show it
    /// `shown` pixels in size, keeping the turns.
    fn read_larger(&mut self, path: &str, shown: (u32, u32)) {
        // `shown` is measured after the turns, which the file does not have.
        let need = self.turns.iter().fold((shown.0 as usize, shown.1 as usize), |n, o| o.size(n.0, n.1));
        match file::load(path, file::Need::AtLeast(need)) {
            Ok(mut l) => {
                for &o in &self.turns {
                    for (picture, _) in &mut l.frames {
                        if let Ok(image) = orient::apply(&picture.image, o) {
                            picture.image = image;
                        }
                    }
                    l.full = o.size(l.full.0, l.full.1);
                }
                self.loaded = Some(l);
                self.unreported = true;
                self.generation = self.generation.wrapping_add(1);
            }
            Err(_) => self.small_only = true,
        }
    }
}

fn read(app: &mut App, ui: &mut Ui) {
    app.view.stale = false;
    let Some(path) = app.path() else { return };
    match file::load(&path, file::Need::Fit(app.view.area)) {
        Ok(l) => {
            app.view.next_at = sys::now_ms().wrapping_add(delay_ms(l.frames[0].1));
            app.view.loaded = Some(l);
            app.view.unreported = true;
        }
        Err(text) => {
            let title = format!("Can't open {}", app.name());
            app.edit_wanted = false;
            app.fail(ui, title, text);
        }
    }
    app.view.generation = app.view.generation.wrapping_add(1);
}

/// The time of an animation frame; the very short ones are slowed as other viewers do.
fn delay_ms(hundredths: u16) -> u32 {
    if hundredths < 2 {
        100
    } else {
        u32::from(hundredths) * 10
    }
}

fn step(app: &mut App, ui: &mut Ui, by: isize) {
    if app.folder.position().1 > 1 {
        app.folder.step(by);
        app.view.reload();
        ui.request_frame();
    }
}

fn trash(app: &mut App, ui: &mut Ui) {
    let Some(path) = app.path() else { return };
    match crate::trash::trash(&path) {
        Ok(()) => {
            app.folder.remove_current();
            app.view.reload();
        }
        Err(_) => {
            let title = format!("Can't move {} to Trash", app.name());
            app.fail(ui, title, String::from("The file was not changed."));
        }
    }
    ui.request_frame();
}

fn print(app: &mut App, ui: &mut Ui) {
    if let (Some(path), true) = (app.path(), app.view.loaded.is_some()) {
        if let Err(text) = super::print::print(ui, &path, &app.view.turns, app.view.frame) {
            let title = format!("Can't print {}", app.name());
            app.fail(ui, title, text);
        }
    }
}

fn separator(ui: &mut Ui) {
    ui.spacer(theme::SP2);
    ui.tool_sep();
    ui.spacer(theme::SP2);
}

/// What the toolbar, the keys, the pointer and the menu asked for in one frame.
#[derive(Default)]
struct Wants {
    /// Pictures to go on (back when negative).
    by: isize,
    /// One zoom step in (1) or out (-1).
    zoom_step: i32,
    fit: bool,
    turn: Option<Orientation>,
    edit: bool,
    info: bool,
    remove: bool,
    rename: bool,
    print: bool,
}

pub fn frame(app: &mut App, ui: &mut Ui) {
    if app.view.stale {
        read(app, ui);
    }
    if app.edit_wanted && app.view.loaded.is_some() {
        app.edit_wanted = false;
        app.start_edit(ui);
        return;
    }
    let mut wants = Wants::default();
    toolbar(app, ui, &mut wants);

    ui.reserve_bottom(theme::STATUS_BAR_H);
    let (w, h) = (ui.width_available(), ui.height_available().max(1));
    let mut area = ui.place(w, h);
    let column = (app.view.info && !ui.is_fullscreen()).then(|| {
        area.w -= info::WIDTH;
        Rect { x: area.x + area.w, w: info::WIDTH, ..area }
    });
    let real = realpx::area(area, ui.canvas().percent());
    app.view.area = (real.w.max(1) as u32, real.h.max(1) as u32);
    if !ui.modal_open() {
        keys(app, ui, &mut wants);
    }
    picture(app, ui, area, &wants);
    if let Some(column) = column {
        info::draw(ui, column, app.view.loaded.as_ref(), &app.dir);
    }
    status(app, ui);
    menu(app, ui, &mut wants);
    rename(app, ui, wants.rename);
    if wants.info {
        app.view.info = !app.view.info;
        ui.request_frame();
    }

    if wants.print {
        print(app, ui);
    }
    if wants.by != 0 {
        step(app, ui, wants.by);
    }
    if let Some(o) = wants.turn {
        app.view.turn(o);
        ui.request_frame();
    }
    if wants.remove {
        trash(app, ui);
    }
    if wants.edit && matches!(app.mode, Mode::View) && app.view.loaded.is_some() {
        app.start_edit(ui);
    }
}

fn toolbar(app: &mut App, ui: &mut Ui, wants: &mut Wants) {
    let has = app.view.loaded.is_some();
    let many = app.folder.position().1 > 1;
    let file = app.folder.current().is_some();
    let zoom = app.view.view.map(|v| (v.percent(), v.zoom() == Zoom::Fit));
    ui.toolbar(|ui| {
        if ui.glyph_button("back", many, false) {
            wants.by = -1;
        }
        if ui.glyph_button("fwd", many, false) {
            wants.by = 1;
        }
        separator(ui);
        if ui.glyph_button("zout", has, false) {
            wants.zoom_step = -1;
        }
        ui.value_box(&zoom.map_or(String::new(), |z| format!("{}%", z.0)), 52);
        if ui.glyph_button("zin", has, false) {
            wants.zoom_step = 1;
        }
        wants.fit |= ui.glyph_button("fit", has, zoom.is_some_and(|z| z.1));
        separator(ui);
        if ui.glyph_button("rotl", has, false) {
            wants.turn = Some(Orientation::RotateLeft);
        }
        if ui.glyph_button("rotr", has, false) {
            wants.turn = Some(Orientation::RotateRight);
        }
        ui.push_right(ui::text_button_width("Edit") + 2 * (theme::ROW_GAP + theme::ICON_BTN_W));
        wants.edit |= ui.tool_button_enabled("Edit", has);
        wants.info |= ui.glyph_button("info", has, app.view.info);
        wants.remove |= ui.glyph_button("bin", file, false);
    });
}

fn keys(app: &mut App, ui: &mut Ui, wants: &mut Wants) {
    wants.print |= ui.ctrl_key('p');
    wants.info |= ui.menu_item("View/Info");
    match ui.key_pressed() {
        Some(k) if k.plain() && k.code == key::LEFT => wants.by = -1,
        Some(k) if k.plain() && k.code == key::RIGHT => wants.by = 1,
        Some(k) if k.plain() && (k.code == key::HOME || k.code == key::END) => {
            if k.code == key::HOME {
                app.folder.first();
            } else {
                app.folder.last();
            }
            app.view.reload();
            ui.request_frame();
        }
        Some(k) if k.plain() && k.code == key::DELETE => wants.remove = true,
        Some(k) if k.plain() && k.code == key::F1 + 1 => wants.rename = true,
        _ => {}
    }
    match ui.char_typed() {
        Some('+' | '=') => wants.zoom_step = 1,
        Some('-') => wants.zoom_step = -1,
        Some('0') => wants.fit = true,
        Some('1') => {
            if let Some(v) = &mut app.view.view {
                v.set_zoom(Zoom::At(percent(100)), v.centre());
                ui.request_frame();
            }
        }
        Some('e' | 'E') => wants.edit = true,
        _ => {}
    }
}

/// The picture itself: the pointer on it, zoom and pan, and the pixels.
fn picture(app: &mut App, ui: &mut Ui, area: Rect, wants: &Wants) {
    ui.canvas().fill(area.x, area.y, area.w, area.h, theme::desktop());
    let pointer = ui.pointer_area(area);
    let percent_now = ui.canvas().percent();
    let real = realpx::area(area, percent_now);
    let under = (realpx::px(pointer.x, percent_now) - real.x, realpx::px(pointer.y, percent_now) - real.y);
    let v = &mut app.view;
    if let Some(l) = &v.loaded {
        let size = (l.full.0 as u32, l.full.1 as u32);
        if v.view.is_none() {
            ui.request_frame(); // the toolbar above was drawn without a zoom figure
        }
        let view = v.view.get_or_insert_with(|| View::new(size, v.area));
        view.resize(v.area);
        let (step, at) = match pointer.scroll.signum() {
            0 => (wants.zoom_step, view.centre()),
            wheel => (wheel, under),
        };
        match step {
            1 => view.zoom_in(at),
            -1 => view.zoom_out(at),
            _ => {}
        }
        if wants.fit {
            view.set_zoom(Zoom::Fit, view.centre());
        }
        if pointer.pressed {
            v.drag = under;
        }
        if pointer.double {
            let to = if view.zoom() == Zoom::Fit { Zoom::At(percent(100)) } else { Zoom::Fit };
            view.set_zoom(to, under);
        } else if pointer.held && view.can_pan() {
            view.pan(under.0 - v.drag.0, under.1 - v.drag.1);
            v.drag = under;
        }
        if step != 0 || wants.fit || pointer.double {
            ui.request_frame(); // the zoom figure is above what changed it
        }
    }
    if pointer.menu && v.loaded.is_some() {
        v.menu = Some((pointer.x, pointer.y));
        ui.request_frame();
    }
    animate(v, ui);
    let scale_started = sys::now_ms();
    draw(v, ui, area);
    if v.unreported {
        v.unreported = false;
        if let Some(l) = &v.loaded {
            let p = l.picture();
            println!(
                "photos: {}x{} decoded at {}x{}: read {} ms, decode {} ms, scale {} ms",
                l.full.0,
                l.full.1,
                p.width(),
                p.height(),
                l.read_ms,
                l.decode_ms,
                sys::now_ms().wrapping_sub(scale_started)
            );
        }
    }
    if let (Some(l), Some(view), false) = (&v.loaded, v.view, v.small_only) {
        if l.shrunk() && view.placement().scaled.0 as usize > l.picture().width() {
            let shown = view.placement().scaled;
            if let Some(path) = app.path() {
                app.view.read_larger(&path, shown);
                ui.request_frame();
            }
        }
    }
}

fn status(app: &App, ui: &mut Ui) {
    let (at, of) = app.folder.position();
    let left = if of == 0 { String::from("No pictures") } else { format!("{} of {}", at, of) };
    let right = app.view.loaded.as_ref().map_or(String::new(), |l| {
        format!("{} x {}, {}", l.full.0, l.full.1, meokit::size::short(l.file_bytes as u64))
    });
    ui.status_bar_parts(&left, &right, false);
}

/// The right-click menu and what it chose.
fn menu(app: &mut App, ui: &mut Ui, wants: &mut Wants) {
    let Some((x, y)) = app.view.menu else { return };
    let items = [
        "Edit\tE",
        "-",
        "Set as wallpaper",
        "Show in Files",
        "Print...\tCtrl+P",
        "-",
        "Rename\tF2",
        "Move to Trash\tDel",
    ];
    let Some(choice) = ui.popup_menu(x, y, &items) else { return };
    app.view.menu = None;
    match choice.map(|i| items[i].split('\t').next().unwrap_or("")) {
        Some("Edit") => wants.edit = true,
        Some("Set as wallpaper") => set_as_wallpaper(app, ui),
        Some("Show in Files") => {
            if sys::launch_args("explorer", &[&app.dir]).is_err() {
                app.fail(ui, String::from("Can't open Files"), String::from("The program could not be started."));
            }
        }
        Some("Print...") => wants.print = true,
        Some("Rename") => wants.rename = true,
        Some("Move to Trash") => wants.remove = true,
        _ => {}
    }
    ui.request_frame();
}

/// The file as it is on disk becomes the wallpaper: turns made in the viewer are not in it.
fn set_as_wallpaper(app: &mut App, ui: &mut Ui) {
    let Some(path) = app.path() else { return };
    if let Err(e) = crate::desktop::set_wallpaper(&path) {
        let title = format!("Can't use {}", app.name());
        app.fail(ui, title, format!("The wallpaper was not changed: {}.", e.reason()));
    }
}

/// The "Rename" prompt: opened when `wanted`, on the file that is shown then.
fn rename(app: &mut App, ui: &mut Ui, wanted: bool) {
    if wanted && app.view.renaming.is_none() {
        app.view.renaming = app.folder.current().map(|n| (String::from(n), String::from(n)));
        ui.request_frame();
    }
    let Some((old, typed)) = &mut app.view.renaming else { return };
    let old = old.clone();
    let Some(answer) = ui.prompt("Rename", "File name", typed, "Rename") else { return };
    let new = String::from(typed.trim());
    app.view.renaming = None;
    if answer && new != old {
        rename_file(app, ui, &old, &new);
    }
    ui.request_frame();
}

fn rename_file(app: &mut App, ui: &mut Ui, old: &str, new: &str) {
    let to = fs::join(&app.dir, new);
    let error = if new.is_empty() || new.contains('/') {
        Some(String::from("That is not a file name."))
    } else if fs::exists(&to) {
        // renaming would replace that file
        Some(String::from("A file of that name exists."))
    } else {
        fs::rename(&fs::join(&app.dir, old), &to).err().map(|e| format!("{}.", e.message()))
    };
    match error {
        Some(text) => dialogs::error(ui, &format!("Can't rename {}", old), &text),
        None => {
            app.folder = photos_core::folder::Folder::new(file::names(&app.dir), new);
        }
    }
}

fn animate(v: &mut Viewer, ui: &mut Ui) {
    let Some(l) = &v.loaded else { return };
    if l.frames.len() < 2 {
        return;
    }
    let now = sys::now_ms();
    if now.wrapping_sub(v.next_at) as i32 >= 0 {
        v.frame = (v.frame + 1) % l.frames.len();
        v.next_at = now.wrapping_add(delay_ms(l.frames[v.frame].1));
        v.generation = v.generation.wrapping_add(1);
    }
    ui.request_frame_in((v.next_at.wrapping_sub(now) as i32).max(1) as u32);
}

fn draw(v: &mut Viewer, ui: &mut Ui, area: Rect) {
    let Some(view) = v.view else { return };
    let mut canvas = core::mem::take(&mut v.canvas);
    let placement = view.placement();
    if let Some(src) = v.picture() {
        if let Some((px, version)) = canvas.pixels(src, &placement, theme::desktop(), Adjust::default(), v.generation) {
            // the place changes with the window alone, and then the pixels do not have to
            let version = version.wrapping_mul(31).wrapping_add((placement.at.1 as u32) << 16 ^ placement.at.0 as u32);
            realpx::paint(ui.canvas(), area, theme::desktop(), version, |s, (x, y)| {
                s.blit(x + placement.at.0, y + placement.at.1, placement.window.w, placement.window.h, px, version);
            });
        }
    }
    v.canvas = canvas;
}
