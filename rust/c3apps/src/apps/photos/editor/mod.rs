//! The editing face of the window: two toolbars (commands, then the settings of the chosen tool), the
//! picture with what the tool draws over it, and the status bar. This file holds the state, the first
//! toolbar and saving; `bars` the tool settings; `picture` what happens on the picture.

mod bars;
mod picture;

use bars::separator;
use super::canvas::Canvas;
use crate::realpx;
use super::{dialogs, file, lettering, App};
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use c3pixel::adjust::Adjust;
use c3pixel::draw::{self, Mask, Point, SUB};
use c3pixel::exif::Exif;
use c3pixel::orient::Orientation;
use c3pixel::{Image, Picture, Rect};
use photos_core::crop::{self, Drag, Handle, Shape};
use photos_core::edit::{self, proportional, Change, Thickness};
use photos_core::save::Format;
use photos_core::view::{View, Zoom, ONE};
use meokit::fs;
use meokit::ui::{self, key, theme, Ui, MOD_SHIFT};

/// Paint colors. They go into the picture, so they are the design's swatches and not theme colors.
const WHITE: u32 = 0xF7F4EC;
const BLACK: u32 = 0x14171D;
/// Overlay of the crop tool, drawn over the picture whatever the theme: the shade outside the selection and
/// the lines of thirds.
const SHADE: u32 = 0x9E00_0000 | BLACK;
const THIRDS: u32 = 0x8C00_0000 | WHITE;
/// Side of a handle of the crop rectangle.
const HANDLE: i32 = 8;
/// Free space around the picture.
const MARGIN: i32 = theme::SP5;
/// Width of a number field.
const NUMBER: i32 = 56;
/// Most points of one pen stroke, and most bytes of one line of text.
const STROKE_MAX: usize = 4096;
const TEXT_MAX: usize = 120;
/// Largest side of a resized picture.
const SIDE_MAX: u32 = 16384;

const TOOLS: [&str; 4] = ["Crop", "Resize", "Draw", "Adjust"];
const CROP: usize = 0;
const RESIZE: usize = 1;
const DRAW: usize = 2;
const ADJUST: usize = 3;
const SHAPES: [(&str, Shape); 5] =
    [("Free", Shape::Free), ("Original", Shape::Original), ("1:1", Shape::Square), ("4:3", Shape::FourThree), ("16:9", Shape::Wide)];
const PENS: [&str; 7] = ["pen", "line", "arrow", "rect", "oval", "text", "blur"];
const PEN: usize = 0;
const TEXT: usize = 5;
const BLUR: usize = 6;
const THICKNESS: [Thickness; 3] = [Thickness::Thin, Thickness::Medium, Thickness::Thick];

/// A line of text being typed, at `at` (the top left of its box, in picture pixels).
struct Lettering {
    at: (i32, i32),
    text: String,
}

pub struct Editor {
    ed: edit::Editor,
    exif: Exif,
    tool: usize,
    view: Option<View>,
    size: (usize, usize),
    canvas: Canvas,
    generation: u32,
    // crop
    shape: usize,
    selection: Rect,
    drag: Option<Drag>,
    fields: [String; 2],
    // resize
    keep: bool,
    percent: usize,
    sizes: [String; 2],
    // draw
    pen: usize,
    ink: usize,
    thickness: usize,
    stroke: Vec<Point>,
    lettering: Option<Lettering>,
    // adjust, not yet part of the picture
    adjust: Adjust,
    pan: Option<(i32, i32)>,
    menu: Option<(i32, i32)>,
    /// The File menu's choice and the frames shown when it was made: it is carried out once the menu is off
    /// the screen, so a dialog does not open over it.
    chosen: Option<(usize, u32)>,
}

impl Editor {
    /// Open the file at full size. `turns` were made in the viewer and become the first changes.
    pub fn open(path: &str, turns: &[Orientation]) -> Result<Editor, String> {
        let mut loaded = file::load(path, file::Need::Full)?;
        let picture = loaded.frames.swap_remove(0).0;
        if picture.width() * picture.height() > file::edit_pixels_max() {
            return Err(file::message(c3pixel::picture::Error::TooLarge));
        }
        let size = (picture.width(), picture.height());
        let mut e = Editor {
            ed: edit::Editor::new(picture),
            exif: loaded.exif,
            tool: CROP,
            view: None,
            size,
            canvas: Canvas::default(),
            generation: 0,
            shape: 0,
            selection: Rect::new(0, 0, size.0 as i32, size.1 as i32),
            drag: None,
            fields: [String::new(), String::new()],
            keep: true,
            percent: 0,
            sizes: [String::new(), String::new()],
            pen: PEN,
            ink: 0,
            thickness: 1,
            stroke: Vec::new(),
            lettering: None,
            adjust: Adjust::default(),
            pan: None,
            menu: None,
            chosen: None,
        };
        e.refresh();
        for &o in turns {
            e.apply(Change::Turn(o));
        }
        Ok(e)
    }

    pub fn dirty(&self) -> bool {
        self.ed.dirty() || self.adjust != Adjust::default()
    }

    /// The picture changed: new pixels, and when the size did, a new view and selection.
    fn refresh(&mut self) {
        let size = (self.ed.picture().width(), self.ed.picture().height());
        if size != self.size {
            self.view = None;
            self.size = size;
        }
        self.generation = self.generation.wrapping_add(1);
        self.drag = None;
        self.stroke.clear();
        self.select(Rect::new(0, 0, size.0 as i32, size.1 as i32));
        self.sizes = if self.percent == 1 {
            [String::from("100"), String::from("100")]
        } else {
            [size.0.to_string(), size.1.to_string()]
        };
    }

    fn select(&mut self, r: Rect) {
        self.selection = r;
        self.fields = [r.w.to_string(), r.h.to_string()];
    }

    fn apply(&mut self, change: Change) -> bool {
        let done = self.ed.apply(change).is_ok();
        self.refresh();
        done
    }

    /// Make what the tools hold part of the picture: the sliders of Adjust and a line of text.
    fn commit(&mut self) {
        if let Some(t) = self.lettering.take() {
            if let Some((area, cover)) = self.stamp(&t) {
                self.apply(Change::Stamp { area, cover, colour: self.colour() });
            }
        }
        if self.adjust != Adjust::default() {
            let change = Change::Adjust(core::mem::take(&mut self.adjust));
            self.apply(change);
        }
    }

    fn colour(&self) -> u32 {
        [theme::red(), theme::yellow(), theme::green(), theme::blue(), WHITE, BLACK][self.ink.min(5)] & 0x00FF_FFFF
    }

    fn width(&self) -> i32 {
        THICKNESS[self.thickness].width(self.size)
    }

    /// The line height of typed text, in picture pixels.
    fn text_height(&self) -> usize {
        (self.size.0.max(self.size.1) / 20 * [3, 4, 6][self.thickness] / 4).max(16)
    }

    /// The box and coverage of a line of text: its height follows the picture's size and the thickness.
    fn stamp(&self, t: &Lettering) -> Option<(Rect, Vec<u8>)> {
        let (w, cover) = lettering::cover(&t.text, self.text_height())?;
        Some((Rect::new(t.at.0, t.at.1, w as i32, (cover.len() / w) as i32), cover))
    }

    fn can_undo(&self) -> bool {
        self.ed.can_undo() || self.adjust != Adjust::default() || self.lettering.is_some()
    }

    fn undo(&mut self) {
        if self.lettering.take().is_some() {
            return;
        }
        if self.adjust != Adjust::default() {
            self.adjust = Adjust::default();
            return;
        }
        let _ = self.ed.undo();
        self.refresh();
    }

    fn redo(&mut self) {
        let _ = self.ed.redo();
        self.refresh();
    }

    fn set_tool(&mut self, tool: usize) {
        if tool != self.tool {
            self.commit();
            self.tool = tool;
            self.refresh();
        }
    }

    fn apply_crop(&mut self) {
        let r = self.selection;
        if r.w as usize != self.size.0 || r.h as usize != self.size.1 {
            self.apply(Change::Crop(r));
        }
    }

    /// The size the Resize fields ask for, when it is a possible one.
    fn resize_target(&self) -> Option<(u32, u32)> {
        let side = |i: usize, now: usize| {
            let v: u32 = self.sizes[i].trim().parse().ok()?;
            let v = if self.percent == 1 { (now as u64 * u64::from(v) + 50) / 100 } else { u64::from(v) };
            u32::try_from(v).ok().filter(|v| (1..=SIDE_MAX).contains(v))
        };
        let (w, h) = (side(0, self.size.0)?, side(1, self.size.1)?);
        ((w as u64 * u64::from(h)) as usize <= file::edit_pixels_max()).then_some((w, h))
    }

    /// One side was typed: with "Keep proportions" the other follows.
    fn typed_size(&mut self, i: usize) {
        if !self.keep {
            return;
        }
        let now = [self.size.0, self.size.1];
        if let Ok(v) = self.sizes[i].trim().parse::<u32>() {
            let other = if self.percent == 1 { v } else { proportional(v, now[i], now[1 - i]) };
            self.sizes[1 - i] = other.to_string();
        }
    }

    /// Keys of a line of text being typed. True when the key was one of them.
    fn type_text(&mut self, ui: &mut Ui) -> bool {
        if self.lettering.is_none() {
            return false;
        }
        ui.grab_keyboard();
        ui.text_input_active(false);
        let k = ui.key_pressed();
        match k {
            Some(k) if k.plain() && k.code == key::ENTER => self.commit(),
            Some(k) if k.plain() && k.code == key::ESC => self.lettering = None,
            _ => {
                if let Some(t) = &mut self.lettering {
                    if matches!(k, Some(k) if k.plain() && k.code == key::BACKSPACE) {
                        t.text.pop();
                    } else if let Some(c) = ui.char_typed() {
                        if t.text.len() < TEXT_MAX {
                            t.text.push(c);
                        }
                    } else {
                        return false;
                    }
                }
            }
        }
        ui.request_frame();
        true
    }
}

/// Write the file: over the opened one when its format can be written, else under a name the user gives.
/// True when the picture is on disk.
pub fn save(app: &mut App, ui: &mut Ui) -> bool {
    let name = app.name();
    let Some(path) = app.path() else { return false };
    let Some(format) = Format::of_name(&name) else { return save_as(app, ui) };
    let super::Mode::Edit(e) = &mut app.mode else { return false };
    if !e.dirty() && e.lettering.is_none() {
        return true; // writing an unchanged picture again would only lose quality
    }
    e.commit();
    let target = dialogs::Target { path, format, quality: photos_core::save::QUALITY };
    let done = dialogs::write(ui, &target, e.ed.picture(), &e.exif);
    if done {
        e.ed.saved_now();
    }
    ui.request_frame();
    done
}

/// Ask where to save; the window then shows the new file.
pub fn save_as(app: &mut App, ui: &mut Ui) -> bool {
    let name = app.name();
    let super::Mode::Edit(e) = &mut app.mode else { return false };
    e.commit();
    ui.request_frame();
    let Some(target) = dialogs::save_as(ui, &app.dir, &name) else { return false };
    if !dialogs::write(ui, &target, e.ed.picture(), &e.exif) {
        return false;
    }
    e.ed.saved_now();
    app.dir = fs::parent(&target.path);
    app.folder = photos_core::folder::Folder::new(file::names(&app.dir), fs::file_name(&target.path));
    true
}

/// What the first toolbar, the keys and the File menu asked for in one frame.
#[derive(Default)]
struct Wants {
    save: bool,
    save_as: bool,
    leave: bool,
    turn: Option<Orientation>,
    undo: bool,
    redo: bool,
}

pub fn frame(app: &mut App, ui: &mut Ui) {
    let super::Mode::Edit(e) = &mut app.mode else { return };
    let modal = ui.modal_open();
    let typing = !modal && e.type_text(ui);
    let mut wants = Wants::default();

    let tool = e.toolbar(ui, &mut wants);
    if tool != e.tool {
        ui.blur(); // the fields of one tool are not those of the next
    }
    e.set_tool(tool);
    ui.toolbar(|ui| match e.tool {
        CROP => e.crop_bar(ui),
        RESIZE => e.resize_bar(ui),
        DRAW => e.draw_bar(ui),
        ADJUST => e.adjust_bar(ui),
        _ => {}
    });

    ui.reserve_bottom(theme::STATUS_BAR_H);
    let (w, h) = (ui.width_available(), ui.height_available().max(1));
    let area = ui.place(w, h);
    e.canvas_area(ui, area);

    if !modal && !typing && !ui.modal_open() {
        e.keys(ui, &mut wants);
    }

    let left = format!("{} x {}", e.size.0, e.size.1);
    let right = format!("{}%", e.view.map_or(100, |v| v.percent()));
    ui.status_bar_parts(&left, &right, false);
    e.file_menu(ui, &mut wants);

    if let Some(o) = wants.turn {
        e.commit();
        e.apply(Change::Turn(o));
        ui.request_frame();
    }
    if wants.undo {
        e.undo();
        ui.request_frame();
    }
    if wants.redo {
        e.redo();
        ui.request_frame();
    }
    if wants.save {
        save(app, ui);
    }
    if wants.save_as {
        save_as(app, ui);
    }
    if wants.leave && app.may_leave(ui) {
        app.end_edit(ui);
    }
}

impl Editor {
    /// The first toolbar. Returns the tool that is chosen in it.
    fn toolbar(&mut self, ui: &mut Ui, wants: &mut Wants) -> usize {
        let (can_undo, can_redo) = (self.can_undo(), self.ed.can_redo());
        let menu_open = self.menu.is_some();
        let (mut tool, mut open_at) = (self.tool, None);
        ui.toolbar(|ui| {
            let (clicked, r) = ui.menu_button("File", menu_open);
            if clicked {
                // the top border of the menu lies on the line under the toolbar
                open_at = Some((r.x, r.y + r.h + (theme::TOOLBAR_H - theme::CTRL_H) / 2));
            }
            separator(ui);
            ui.segmented(&TOOLS, &mut tool);
            separator(ui);
            for (icon, o) in [
                ("rotl", Orientation::RotateLeft),
                ("rotr", Orientation::RotateRight),
                ("fliph", Orientation::FlipH),
                ("flipv", Orientation::FlipV),
            ] {
                if ui.glyph_button(icon, true, false) {
                    wants.turn = Some(o);
                }
            }
            separator(ui);
            wants.undo |= ui.glyph_button("undo", can_undo, false);
            wants.redo |= ui.glyph_button("redo", can_redo, false);
        });
        if open_at.is_some() {
            self.menu = open_at;
            ui.request_frame();
        }
        tool
    }

    fn keys(&mut self, ui: &mut Ui, wants: &mut Wants) {
        if let Some(k) = ui.key_pressed() {
            let shift = k.mods & MOD_SHIFT != 0;
            if k.ctrl() {
                match char::from_u32(k.code).map(|c| c.to_ascii_lowercase()) {
                    Some('s') if shift => wants.save_as = true,
                    Some('s') => wants.save = true,
                    Some('z') if shift => wants.redo = true,
                    Some('z') => wants.undo = true,
                    Some('y') => wants.redo = true,
                    _ => {}
                }
            } else if k.code == key::ESC {
                wants.leave = true;
            }
        }
        if ui.has_focus() {
            return; // a field takes the characters
        }
        let Some(v) = &mut self.view else { return };
        match ui.char_typed() {
            Some('+' | '=') => v.zoom_in(v.centre()),
            Some('-') => v.zoom_out(v.centre()),
            Some('0') => v.set_zoom(Zoom::Fit, v.centre()),
            _ => return,
        }
        ui.request_frame();
    }

    fn file_menu(&mut self, ui: &mut Ui, wants: &mut Wants) {
        if let Some((x, y)) = self.menu {
            let items = ["Save\tCtrl+S", "Save as...\tCtrl+Shift+S", "-", "Cancel\tEsc"];
            if let Some(choice) = ui.popup_menu(x, y, &items) {
                self.menu = None;
                self.chosen = choice.map(|c| (c, ui.frames_shown()));
                ui.request_frame();
            }
        }
        let Some((choice, stamp)) = self.chosen else { return };
        if ui.frames_shown() <= stamp {
            ui.request_frame();
            return;
        }
        self.chosen = None;
        match choice {
            0 => wants.save = true,
            1 => wants.save_as = true,
            3 => wants.leave = true,
            _ => {}
        }
    }
}
