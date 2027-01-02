//! The window: a document, its pages one under another, with zoom and printing. Pages are drawn by the program
//! `pdfrender`, which has no permission (crate::doc); where they stand is in crate::layout. Scrolling is in logical
//! pixels; the pages are drawn in the real pixels of the window (docs/graphics/ui-scale.md).
//!
//! `pdf [file]`. Without a file the window is small and offers to open one. A file given at the start that cannot
//! be opened shows nothing but the error.

use crate::doc::{Document, Reply};
use crate::layout::{self, Layout, TILE};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use c3apps::realpx;
use meokit::chooser::{self, Answer, Chooser, Filter};
use meokit::fs;
use meokit::gfx::{font_height, Font};
use meokit::pdfproto::{self as proto, Tile};
use meokit::ui::{self, key, theme, Rect, Ui};
use meokit::win;

/// The window of a document, without title bar and border.
const WIDTH: i32 = 640;
const HEIGHT: i32 = 480;
/// The window that only offers to open a file: 200 high with its title bar.
const EMPTY_WIDTH: i32 = 248;
const EMPTY_HEIGHT: i32 = 200 - theme::TITLE_H;
const MIN_WIDTH: i32 = 440;
const MIN_HEIGHT: i32 = 240;
/// Largest file that is opened.
const MAX_FILE: usize = proto::MAX_FILE;
/// The drawn squares that are kept: the screen shows about six, so this holds some pages back and forth.
const CACHE: usize = 24;
/// Widths of the two boxes of the toolbar.
const PAGE_W: i32 = 40;
const ZOOM_W: i32 = 52;
/// How far an arrow key moves.
const LINE: i32 = 40;
/// The error window, from the design.
const ERROR_WIDTH: i32 = 360;
const ERROR_HEIGHT: i32 = 91;
/// While the helper works, the app looks this often.
const LOOK_MS: u32 = 10;
const FILTER: Filter = Filter::Only("PDF files", "pdf");
/// The window that asks for the password of a file.
const ASK_WIDTH: i32 = 360;
const ASK_HEIGHT: i32 = 123;

struct Square {
    at: (usize, i32, i32),
    tile: Tile,
    pixels: Vec<u32>,
    used: u32,
}

struct App {
    path: String,
    /// The helper that has the document; `None` before one is open.
    doc: Option<Document>,
    /// Page sizes; empty until the helper has read the document.
    sizes: Vec<(u32, u32)>,
    file_bytes: u64,
    /// `None` until the first frame knows the width of the window.
    zoom: Option<i32>,
    fit: bool,
    pages: Layout,
    /// The interface size of the window, and `pages` in its real pixels.
    percent: i32,
    real: Layout,
    offset: i32,
    pan: i32,
    /// Where to scroll to in this frame.
    go: Option<i32>,
    drag: (i32, i32),
    view: (i32, i32),
    squares: Vec<Square>,
    frame: u32,
    /// What the page field holds while it is typed into.
    typed: Option<String>,
    chooser: Option<Chooser>,
    /// A message to show once the window behind it is up to date: (title, line, frames shown when set).
    error: Option<(String, String, u32)>,
    /// The file wants a password: (the one given was wrong, frames shown when set).
    locked: Option<(bool, u32)>,
    /// A password was given for the file that is being opened.
    tried: bool,
}

impl App {
    fn new() -> App {
        App {
            path: String::new(),
            doc: None,
            sizes: Vec::new(),
            file_bytes: 0,
            zoom: None,
            fit: false,
            pages: Layout::default(),
            percent: 100,
            real: Layout::default(),
            offset: 0,
            pan: 0,
            go: None,
            drag: (0, 0),
            view: (WIDTH, HEIGHT),
            squares: Vec::new(),
            frame: 0,
            typed: None,
            chooser: None,
            error: None,
            locked: None,
            tried: false,
        }
    }

    fn fail(&mut self, ui: &mut Ui, why: &str) {
        let title = format!("Can't open {}", fs::file_name(&self.path));
        self.error = Some((title, String::from(why), ui.frames_shown()));
        self.close_document();
        ui.request_frame();
    }

    fn close_document(&mut self) {
        self.doc = None;
        self.sizes.clear();
        self.squares.clear();
        self.path.clear();
        self.zoom = None;
        self.fit = false;
        (self.offset, self.pan, self.go, self.typed) = (0, 0, Some(0), None);
    }

    fn open(&mut self, ui: &mut Ui, path: &str) {
        self.open_with(ui, path, "");
    }

    fn open_with(&mut self, ui: &mut Ui, path: &str, password: &str) {
        match self.start(path, password) {
            Ok(()) => ui.request_frame(),
            Err(why) => self.fail(ui, &why),
        }
    }

    /// Read the file and give it to a new helper.
    fn start(&mut self, path: &str, password: &str) -> Result<(), String> {
        self.close_document();
        self.tried = !password.is_empty();
        self.path = String::from(path);
        let file = match fs::stat(path) {
            Ok((_, true)) => return Err(String::from("This is a folder.")),
            Ok((size, _)) if size > MAX_FILE as u64 => return Err(String::from("The file is larger than 64 MB.")),
            _ => fs::read_with_room(path, MAX_FILE, 0).map_err(|e| format!("{}.", e.message()))?,
        };
        self.file_bytes = file.len() as u64;
        self.doc = Some(Document::open(&file, password).ok_or_else(|| String::from("The viewer could not be started."))?);
        Ok(())
    }

    /// Open the file the program was started with and wait for the helper's first answer, before there is a
    /// window. `Err`: the title and the line of the error, which is then all that is shown.
    fn preload(&mut self, path: &str) -> Result<(), (String, String)> {
        let title = format!("Can't open {}", fs::file_name(path));
        if let Err(why) = self.start(path, "") {
            return Err((title, why));
        }
        loop {
            match self.doc.as_mut().and_then(Document::poll) {
                Some(Reply::Opened(sizes)) => self.sizes = sizes,
                Some(Reply::Failed(proto::FAIL_PASSWORD)) => {
                    self.doc = None;
                    self.locked = Some((false, 0));
                }
                Some(Reply::Failed(reason)) => return Err((title, String::from(refusal(reason)))),
                Some(Reply::Pixels(..)) | None => {
                    meokit::sys::sleep_ms(LOOK_MS);
                    continue;
                }
            }
            return Ok(());
        }
    }

    /// Take what the helper sent.
    fn receive(&mut self, ui: &mut Ui) {
        let Some(reply) = self.doc.as_mut().and_then(Document::poll) else { return };
        ui.request_frame();
        match reply {
            Reply::Opened(sizes) => {
                // a window that only offered to open a file grows for the pages
                if ui.width_available() < MIN_WIDTH {
                    ui.resize_window(WIDTH, HEIGHT);
                }
                self.sizes = sizes;
            }
            Reply::Pixels(tile, pixels) => {
                // one asked for before the zoom changed is of no use
                if self.zoom.is_some_and(|z| layout::real_scale(z, self.percent) == tile.scale) {
                    let at = (tile.page as usize, tile.x as i32 / TILE, tile.y as i32 / TILE);
                    if self.squares.len() >= CACHE {
                        if let Some(old) = (0..self.squares.len()).min_by_key(|&i| self.squares[i].used) {
                            self.squares.swap_remove(old);
                        }
                    }
                    self.squares.push(Square { at, tile, pixels, used: self.frame });
                }
            }
            Reply::Failed(proto::FAIL_PASSWORD) => {
                self.doc = None;
                self.locked = Some((self.tried, ui.frames_shown()));
            }
            Reply::Failed(reason) => self.fail(ui, refusal(reason)),
        }
    }

    fn set_zoom(&mut self, zoom: i32) {
        let old = self.zoom.replace(zoom);
        if old != Some(zoom) {
            // what is at the top of the view stays there
            let before = self.pages.height.max(1);
            self.pages = Layout::new(&self.sizes, zoom);
            self.real = self.pages.at_percent(self.percent);
            if old.is_some() {
                let at = i64::from(self.offset) * i64::from(self.pages.height) / i64::from(before);
                self.go = Some(at as i32);
            }
            self.squares.clear();
        }
    }

    /// The window is drawn at another interface size: the same pages at the same place, drawn anew.
    fn set_percent(&mut self, percent: i32) {
        if self.percent != percent {
            self.percent = percent;
            self.real = self.pages.at_percent(percent);
            self.squares.clear();
        }
    }

    fn page(&self) -> usize {
        self.pages.current(self.offset, self.view.1)
    }

    fn go_to(&mut self, ui: &mut Ui, page: usize) {
        self.go = Some(self.pages.top_of(page.min(self.sizes.len().saturating_sub(1))));
        self.typed = None;
        ui.request_frame();
    }
}

/// Why the helper refused a file, other than for its password.
fn refusal(reason: u8) -> &'static str {
    match reason {
        proto::FAIL_TOO_BIG => "The file has too many pages.",
        _ => "The file is damaged.",
    }
}

#[derive(Default)]
struct Wants {
    /// Pages to go on (back when negative).
    by: isize,
    /// One zoom step in (1) or out (-1).
    zoom_step: i32,
    fit: bool,
    open: bool,
    print: bool,
}

fn separator(ui: &mut Ui) {
    ui.spacer(theme::SP2);
    ui.tool_sep();
    ui.spacer(theme::SP2);
}

fn toolbar(app: &mut App, ui: &mut Ui, wants: &mut Wants) {
    let has = !app.sizes.is_empty() && app.zoom.is_some();
    let count = app.sizes.len();
    let at = if has { app.page() } else { 0 };
    let zoom = app.zoom.map_or(String::new(), |z| format!("{}%", z));
    let mut go = None;
    ui.toolbar(|ui| {
        if ui.glyph_button("back", has && at > 0, false) {
            wants.by = -1;
        }
        if ui.glyph_button("fwd", has && at + 1 < count, false) {
            wants.by = 1;
        }
        let number = if has { format!("{}", at + 1) } else { String::new() };
        let mut field = app.typed.clone().unwrap_or(number);
        let (changed, enter) = ui.text_input_w(&mut field, PAGE_W);
        if changed {
            app.typed = Some(field.clone());
        }
        if enter {
            go = field.trim().parse::<usize>().ok().filter(|&n| n >= 1);
            app.typed = None;
        }
        ui.muted(&if has { format!("of {}", count) } else { String::new() });
        separator(ui);
        if ui.glyph_button("zout", has, false) {
            wants.zoom_step = -1;
        }
        ui.value_box(&zoom, ZOOM_W);
        if ui.glyph_button("zin", has, false) {
            wants.zoom_step = 1;
        }
        wants.fit |= ui.glyph_button("fitw", has, app.fit);
        ui.push_right(ui::text_button_width("Print"));
        wants.print |= ui.button_enabled("Print", has);
    });
    if let Some(n) = go {
        ui.blur();
        app.go_to(ui, n - 1);
    }
}

fn keys(app: &mut App, ui: &mut Ui, wants: &mut Wants) {
    wants.open |= ui.ctrl_key('o');
    if ui.ctrl_key('w') {
        ui.close();
    }
    if app.sizes.is_empty() {
        return;
    }
    wants.print |= ui.ctrl_key('p');
    let screen = (app.view.1 - LINE).max(LINE);
    if let Some(k) = ui.key_pressed().filter(|k| k.plain()) {
        let to = match k.code {
            key::UP => Some(app.offset - LINE),
            key::DOWN => Some(app.offset + LINE),
            key::PGUP => Some(app.offset - screen),
            key::PGDN => Some(app.offset + screen),
            key::HOME => Some(0),
            key::END => Some(app.pages.height),
            _ => None,
        };
        match k.code {
            key::LEFT => app.pan = app.pages.clamp_pan(app.pan - LINE, app.view.0),
            key::RIGHT => app.pan = app.pages.clamp_pan(app.pan + LINE, app.view.0),
            _ => {}
        }
        if to.is_some() || k.code == key::LEFT || k.code == key::RIGHT {
            app.go = to.or(app.go);
            app.typed = None;
            ui.request_frame();
        }
    }
    match ui.char_typed() {
        Some('+' | '=') => wants.zoom_step = 1,
        Some('-') => wants.zoom_step = -1,
        Some('0') => wants.fit = true,
        _ => {}
    }
}

/// The pages that show, and the next square the helper is to draw.
fn pages(app: &mut App, ui: &mut Ui) {
    let (w, h) = (ui.width_available(), ui.height_available().max(1));
    if app.sizes.is_empty() {
        let area = ui.place(w, h);
        ui.canvas().fill(area.x, area.y, area.w, area.h, theme::desktop());
        return;
    }
    app.set_percent(ui.canvas().percent());
    if app.zoom.is_none() {
        // 100% when the pages fit at it, else the width of the window
        let fitted = layout::fit_width(&app.sizes, w - theme::SCROLL_W);
        app.fit = fitted < 100;
        app.set_zoom(fitted.min(100));
        ui.request_frame(); // the toolbar above was drawn without its figures
    } else if app.fit {
        let fitted = layout::fit_width(&app.sizes, w - theme::SCROLL_W);
        if app.zoom != Some(fitted) {
            app.set_zoom(fitted);
            ui.request_frame();
        }
    }
    let height = app.pages.height;
    let was = app.offset;
    ui.scroll_view(h, height, LINE, |ui, view| {
        if let Some(to) = app.go.take() {
            view.scroll_to(to);
        }
        app.offset = view.offset.clamp(0, (height - view.rect.h).max(0));
        view.offset = app.offset;
        let area = view.rect;
        app.view = (area.w, area.h);
        app.pan = app.pages.clamp_pan(app.pan, area.w);
        ui.canvas().fill(area.x, area.y, area.w, area.h, theme::desktop());
        let pointer = ui.pointer_area(area);
        if pointer.pressed {
            app.drag = (pointer.x, pointer.y);
        } else if pointer.held && app.pages.width > area.w {
            app.pan = app.pages.clamp_pan(app.pan - (pointer.x - app.drag.0), area.w);
            app.drag = (pointer.x, pointer.y);
        }
        draw(app, ui, area);
    });
    if was != app.offset {
        app.typed = None;
        ui.request_frame(); // the page number is above what changed it
    }
}

fn draw(app: &mut App, ui: &mut Ui, area: Rect) {
    app.frame = app.frame.wrapping_add(1);
    let Some(zoom) = app.zoom else { return };
    // from here on in real pixels, from the top left corner of the area
    let (percent, scale) = (app.percent, layout::real_scale(zoom, app.percent));
    let size = realpx::area(area, percent);
    let (offset, pan) = (layout::real(app.offset, percent), layout::real(app.pan, percent));
    let shown = app.real.visible(offset, pan, size.w, size.h);
    let corner = |i: usize| (app.real.left(i, size.w, pan), app.real.pages[i].0 - offset);
    let mut missing = None;
    let mut version = scale;
    for &at in &shown {
        let (i, column, row) = at;
        let (_, w, h) = app.real.pages[i];
        let (x, y) = corner(i);
        let square = app.squares.iter_mut().find(|s| s.at == at);
        for v in [i as i32, column, row, x, y, square.is_some() as i32] {
            version = version.wrapping_mul(31).wrapping_add(v as u32);
        }
        if let Some(square) = square {
            square.used = app.frame;
        } else if missing.is_none() {
            let (x, y) = (column * TILE, row * TILE);
            let (w, h) = ((w - x).min(TILE), (h - y).min(TILE));
            missing = Some(Tile { page: i as u32, scale, x: x as u32, y: y as u32, w: w as u32, h: h as u32 });
        }
    }
    realpx::paint(ui.canvas(), area, theme::desktop(), version, |s, (ox, oy)| {
        // white paper first, in both themes
        let mut last = usize::MAX;
        for &(i, _, _) in &shown {
            if i != last {
                let (x, y) = corner(i);
                s.fill(ox + x, oy + y, app.real.pages[i].1, app.real.pages[i].2, 0xFFFF_FFFF);
                last = i;
            }
        }
        for &at in &shown {
            let (i, column, row) = at;
            let Some(square) = app.squares.iter().find(|s| s.at == at) else { continue };
            let (x, y) = corner(i);
            let version = (zoom as u32) << 20 ^ (i as u32) << 8 ^ (row as u32) << 4 ^ column as u32;
            s.blit(ox + x + column * TILE, oy + y + row * TILE, square.tile.w as i32, square.tile.h as i32, &square.pixels, version);
        }
    });
    if let (Some(tile), Some(doc)) = (missing, app.doc.as_mut()) {
        if !doc.busy() {
            doc.ask(tile);
        }
    }
}

fn status(app: &App, ui: &mut Ui) {
    let (left, right) = match app.sizes.get(if app.zoom.is_some() { app.page() } else { 0 }) {
        Some(&size) => (layout::paper(size), meokit::size::short(app.file_bytes)),
        None => (String::new(), String::new()),
    };
    ui.status_bar_parts(&left, &right, false);
}

/// A question of fixed size: its third title bar button is grey.
fn question(width: i32, height: i32) -> win::Opts<'static> {
    win::Opts { title: "PDF", pos: None, size: (width, height), flags: 0 }
}

/// "Can't open x" and why, with an OK button.
fn error_frame(ui: &mut Ui, title: &str, text: &str) {
    ui.menubar("PDF", &[]);
    ui.edge_to_edge();
    ui.spacer(theme::SP4);
    for (font, line, color) in [(Font::Bold, title, theme::fg()), (Font::Body, text, theme::text2())] {
        let r = ui.place(ui.width_available(), 20);
        let shown = ui::fit_text(font, line, r.w - 2 * theme::SP4);
        ui.canvas().text(font, r.x + theme::SP4, r.y + (r.h - font_height(font)) / 2, &shown, color);
        ui.spacer(theme::SP2);
    }
    ui.spacer((ui.height_available() - theme::CTRL_H - theme::SP4).max(0));
    let first = ui.frames_shown() == 0;
    let mut done = matches!(ui.key_pressed(), Some(k) if k.plain() && k.code == key::ESC);
    ui.row(|ui| {
        ui.push_right(ui::text_button_width("OK") + theme::SP4);
        if first {
            ui.focus_next();
        }
        done |= ui.primary_button("OK");
    });
    if done {
        ui.close();
    }
}

/// The error over the window of the viewer.
fn error(over: &mut Ui, title: &str, text: &str) {
    over.run_over_yielding(&question(ERROR_WIDTH, ERROR_HEIGHT), |ui| error_frame(ui, title, text));
}

/// The error as the only window, when the file the program was started with cannot be opened.
fn error_alone(title: &str, text: &str) {
    if let Some(window) = win::create(&question(ERROR_WIDTH, ERROR_HEIGHT)) {
        ui::attach_fixed(window, |ui| error_frame(ui, title, text));
    }
}

/// The document as the Print dialog takes it.
struct Printed<'a> {
    doc: &'a mut Document,
    sizes: &'a [(u32, u32)],
    path: &'a str,
    current: usize,
}

impl printkit::Source for Printed<'_> {
    fn name(&self) -> &str {
        fs::file_name(self.path)
    }

    fn pages(&self) -> usize {
        self.sizes.len()
    }

    fn current(&self) -> usize {
        self.current
    }

    fn folder(&self) -> String {
        fs::parent(self.path)
    }

    fn size(&self, page: usize) -> (u32, u32) {
        self.sizes.get(page).copied().unwrap_or((59528, 84189))
    }

    fn render(&mut self, page: usize, width: u32, height: u32) -> Option<Vec<u32>> {
        self.doc.page(page, self.size(page).0, width, height)
    }
}

fn print(app: &mut App, ui: &mut Ui) {
    let current = app.page();
    let Some(doc) = app.doc.as_mut() else { return };
    let mut source = Printed { doc, sizes: &app.sizes, path: &app.path, current };
    printkit::dialog::print(ui, "PDF", &mut source);
    ui.request_frame();
}

/// "x is protected": ask for the password and open the file with it.
fn unlock(app: &mut App, over: &mut Ui, wrong: bool) {
    let title = format!("{} is protected", fs::file_name(&app.path));
    let mut password = String::new();
    let mut give = false;
    over.run_over_yielding(&question(ASK_WIDTH, ASK_HEIGHT), |ui| {
        ui.menubar("PDF", &[]);
        ui.edge_to_edge();
        ui.spacer(theme::SP4);
        let note = if wrong { "That password is not right." } else { "Type its password to open it." };
        for (font, line, color) in [(Font::Bold, title.as_str(), theme::fg()), (Font::Body, note, theme::text2())] {
            let r = ui.place(ui.width_available(), 20);
            let shown = ui::fit_text(font, line, r.w - 2 * theme::SP4);
            ui.canvas().text(font, r.x + theme::SP4, r.y + (r.h - font_height(font)) / 2, &shown, color);
            ui.spacer(theme::SP2);
        }
        let first = ui.frames_shown() == 0;
        let mut enter = false;
        ui.row(|ui| {
            ui.spacer(theme::SP4);
            if first {
                ui.autofocus();
            }
            enter = ui.password_input(&mut password).1;
            ui.spacer(theme::SP4);
        });
        ui.spacer((ui.height_available() - theme::CTRL_H - theme::SP4).max(0));
        let mut cancel = matches!(ui.key_pressed(), Some(k) if k.plain() && k.code == key::ESC);
        ui.row(|ui| {
            let width = ui::text_button_width("Cancel") + ui::text_button_width("OK") + theme::ROW_GAP;
            ui.push_right(width + theme::SP4);
            cancel |= ui.button("Cancel");
            enter |= ui.primary_button_enabled("OK", !password.is_empty());
        });
        give = enter && !cancel && !password.is_empty();
        if give || cancel {
            ui.close();
        }
    });
    if give {
        let path = app.path.clone();
        app.open_with(over, &path, &password);
    } else {
        app.close_document();
    }
    meokit::editor::wipe_password(&mut password);
    over.request_frame();
}

/// Show the chooser while one is wanted and act on its answer.
fn choose(app: &mut App, ui: &mut Ui, wanted: bool) {
    if wanted && app.chooser.is_none() {
        let folder = if app.path.is_empty() { String::new() } else { fs::parent(&app.path) };
        match chooser::choose_open(ui, FILTER, &folder) {
            Ok(c) => app.chooser = Some(c),
            Err(_) => app.error = Some((String::from("Can't open a file"), String::from("The file chooser could not be started."), ui.frames_shown())),
        }
        ui.request_frame();
    }
    let Some(answer) = app.chooser.as_mut().and_then(|c| c.poll(ui)) else { return };
    app.chooser = None;
    if let Answer::Chosen(choice) = answer {
        app.open(ui, choice.path());
    }
    ui.request_frame();
}

/// The small window without a file: one button.
fn empty(ui: &mut Ui, wants: &mut Wants) {
    let (w, h) = (ui.width_available(), ui.height_available());
    ui.spacer(((h - theme::CTRL_H) / 2).max(0));
    ui.row(|ui| {
        ui.spacer(((w - ui::text_button_width("Open...")) / 2).max(0));
        wants.open |= ui.primary_button("Open...");
    });
    wants.open |= ui.ctrl_key('o');
    if ui.ctrl_key('w') {
        ui.close();
    }
}

fn frame(app: &mut App, ui: &mut Ui, title: &mut String) {
    ui.menubar("PDF", &[]);
    ui.edge_to_edge();
    app.receive(ui);
    let name = if app.path.is_empty() { "PDF" } else { fs::file_name(&app.path) };
    if name != title {
        *title = String::from(name);
        ui.set_title(title);
    }
    ui.set_document(&app.path);
    let mut wants = Wants::default();
    // the small window stays until there are pages, or a question about the file
    if app.path.is_empty() || (app.sizes.is_empty() && ui.width_available() < MIN_WIDTH) {
        empty(ui, &mut wants);
    } else {
        ui.min_size(MIN_WIDTH, MIN_HEIGHT);
        toolbar(app, ui, &mut wants);
        ui.reserve_bottom(theme::STATUS_BAR_H);
        if !ui.modal_open() {
            keys(app, ui, &mut wants);
        }
        pages(app, ui);
        status(app, ui);
        if wants.by != 0 {
            let to = app.page().saturating_add_signed(wants.by);
            app.go_to(ui, to);
        }
        if let Some(zoom) = app.zoom {
            if wants.zoom_step != 0 {
                app.fit = false;
                app.set_zoom(if wants.zoom_step > 0 { layout::zoom_in(zoom) } else { layout::zoom_out(zoom) });
                ui.request_frame();
            }
            if wants.fit {
                app.fit = !app.fit;
                ui.request_frame();
            }
        }
    }
    if wants.print {
        print(app, ui);
    }
    choose(app, ui, wants.open);
    if app.doc.as_ref().is_some_and(Document::busy) {
        ui.request_frame_in(LOOK_MS);
    }
    if let Some((wrong, stamp)) = app.locked {
        if ui.frames_shown() > stamp {
            app.locked = None;
            unlock(app, ui, wrong);
        } else {
            ui.request_frame();
        }
    }
    if let Some((_, _, stamp)) = app.error {
        if ui.frames_shown() > stamp {
            if let Some((title, text, _)) = app.error.take() {
                error(ui, &title, &text);
                ui.request_frame();
            }
        } else {
            ui.request_frame();
        }
    }
}

pub fn main(args: Vec<String>) {
    let mut app = App::new();
    // a relative name is meant from the folder of whoever started the viewer
    let first = args.get(1).filter(|p| !p.is_empty()).map(|p| match fs::current_dir() {
        Some(dir) if !p.starts_with('/') => fs::join(&dir, p),
        _ => p.clone(),
    });
    if let Some(path) = &first {
        if let Err((title, why)) = app.preload(path) {
            return error_alone(&title, &why);
        }
    }
    let (w, h) = if first.is_some() { (WIDTH, HEIGHT) } else { (EMPTY_WIDTH, EMPTY_HEIGHT) };
    let mut title = String::new();
    ui::run("PDF", w, h, |ui: &mut Ui| frame(&mut app, ui, &mut title));
}
