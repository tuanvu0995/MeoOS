//! The window: the list of recordings at the left; at the right the recording in progress, the chosen
//! recording with its picture and the play controls, or only the Record button.

use crate::engine::{self, Command, Engine, Phase, Status, BARS};
use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;
use c3apps::recorder::{self, DateTime, Entry, Found, NameError};
use c3apps::{wav, zonepick};
use core::cell::RefCell;
use meokit::fs::{self, File, Mode, Seek};
use meokit::gfx::{font_height, text_width, Font};
use meokit::tz::Table;
use meokit::ui::{self, key, theme, Icon, ListEvent, ListItem, Rect, Ui, FILL};
use meokit::{sandbox, settings, size, sys};

const WINDOW_W: i32 = 700;
const WINDOW_H: i32 = 360 - meokit::theme_tokens::TITLE_H;
const LIST_W: i32 = 300;
const BUTTON_W: i32 = 84;
const WAVE_H: i32 = 48;
/// Bytes read for one bar of a recording's picture.
const SAMPLE_BYTES: usize = 2048;

/// What the buttons, keys and menus ask for.
#[derive(Clone, Copy, PartialEq)]
enum Act {
    Record,
    Pause,
    Stop,
    Play,
    Rename,
    Show,
    Delete,
}

/// The picture and length of the chosen recording.
struct Picture {
    file: String,
    levels: Vec<u8>,
    bytes: u64,
    /// When the file was last written: the date of a recording whose name no longer has one.
    written: Option<DateTime>,
}

struct App {
    engine: Engine,
    status: Status,
    folder: String,
    entries: Vec<Entry>,
    /// The file name of the chosen recording.
    chosen: Option<String>,
    picture: Option<Picture>,
    /// Where the next Play starts.
    cursor_ms: u64,
    /// The file being recorded.
    taking: Option<String>,
    /// The name field of Rename while it is open, and whether it still has to take the keyboard.
    rename: Option<String>,
    focus_rename: bool,
    menu: Option<(i32, i32)>,
    confirm_delete: bool,
    error: String,
    free: Option<u64>,
    free_at: u32,
}

/// `utc` as the user's date and time.
fn local(utc: u32) -> DateTime {
    let zone = settings::get_string("time.zone").unwrap_or_default();
    let table = settings::time_zone_table().unwrap_or_default();
    let offset = zonepick::utc_offset(Table::new(&table).as_ref(), &zone, utc);
    DateTime::from_unix(utc, offset)
}

/// The peak of `BARS` short pieces spread over the file: enough for its shape, and quick for long files.
fn picture_of(path: &str, file: &str) -> Option<Picture> {
    let mut f = File::open(path, Mode::Read).ok()?;
    let bytes = f.metadata().ok()?.size;
    let mut head = vec![0u8; wav::PARSE_LEN.min(bytes as usize)];
    engine::read_full(&mut f, &mut head).ok()?;
    let info = wav::parse(&head, bytes).ok()?;
    let frame = info.spec.frame_bytes() as u64;
    let mut piece = [0u8; SAMPLE_BYTES];
    let mut levels = Vec::new();
    for i in 0..BARS as u64 {
        let at = info.data_offset + info.frames() * i / BARS as u64 * frame;
        f.seek(Seek::Start(at)).ok()?;
        let got = engine::read_full(&mut f, &mut piece).ok()?;
        let peak = piece[..got].chunks_exact(2).map(|b| (i16::from_le_bytes([b[0], b[1]]) as i32).unsigned_abs()).max().unwrap_or(0);
        levels.push((peak * 100 / 32768).min(100) as u8);
    }
    let written = fs::modified(path).ok().and_then(|(s, _)| u32::try_from(s).ok()).filter(|&s| s > 0).map(local);
    Some(Picture { file: String::from(file), levels, bytes, written })
}

/// Bars around the middle line of `r`, the first `lit` of them in the accent. The newest stand at the right
/// while a recording has fewer than `BARS`.
fn wave(ui: &mut Ui, r: Rect, levels: &[u8], lit: usize) {
    let step = (r.w / BARS as i32).max(2);
    let width = (step / 2).max(1);
    let x0 = r.x + (r.w - step * BARS as i32) / 2;
    let skip = BARS - levels.len().min(BARS);
    for i in 0..BARS {
        let level = if i < skip { 0 } else { levels[i - skip] as i32 };
        // speech peaks far below full scale: the square root keeps it visible
        let h = 2 + (isqrt(level as u32 * 100) as i32) * (r.h - 2) / 100;
        let color = if i < lit { theme::accent() } else { theme::line() };
        ui.canvas().rrect(x0 + i as i32 * step, r.y + (r.h - h) / 2, width, h, width / 2, color);
    }
}

fn isqrt(v: u32) -> u32 {
    let mut r = 0;
    while (r + 1) * (r + 1) <= v {
        r += 1;
    }
    r
}

/// A button of the row at the bottom of the right pane; `dot` marks Record.
fn button(ui: &mut Ui, x: i32, y: i32, label: &str, dot: bool) -> bool {
    let r = Rect { x, y, w: BUTTON_W, h: theme::CTRL_H };
    let mut clicked = false;
    ui.region(r, |ui| clicked = ui.button_w(if dot { "  Record" } else { label }, BUTTON_W, false, true));
    if dot {
        let left = x + (BUTTON_W - text_width(Font::Small, "  Record")) / 2;
        ui.canvas().circle(left + 3, y + theme::CTRL_H / 2, 4, theme::red());
    }
    clicked
}

/// Text with its middle at `cx`.
fn centred(ui: &mut Ui, font: Font, cx: i32, y: i32, text: &str, dim: bool) {
    let x = cx - text_width(font, text) / 2;
    ui.canvas().text(font, x, y, text, if dim { theme::text2() } else { theme::fg() });
}

impl App {
    fn new() -> App {
        let folder = fs::join(&sandbox::home_dir(), recorder::FOLDER);
        let mut app = App {
            engine: Engine::start(),
            status: Status::default(),
            folder,
            entries: Vec::new(),
            chosen: None,
            picture: None,
            cursor_ms: 0,
            taking: None,
            rename: None,
            focus_rename: false,
            menu: None,
            confirm_delete: false,
            error: String::new(),
            free: None,
            free_at: 0,
        };
        app.reload();
        app.choose(app.entries.first().map(|e| e.file.clone()));
        app
    }

    fn path(&self, file: &str) -> String {
        fs::join(&self.folder, file)
    }

    /// Read the folder again. The recording in progress is not in the list: it has a line of its own.
    fn reload(&mut self) {
        let mut files: Vec<(String, Vec<u8>, u64)> = Vec::new();
        for e in fs::read_dir(&self.folder).unwrap_or_default() {
            if e.is_dir || e.is_link || !recorder::is_recording_file(&e.name) || self.taking.as_deref() == Some(&e.name) {
                continue;
            }
            let Ok(mut f) = File::open(&self.path(&e.name), Mode::Read) else { continue };
            let mut head = vec![0u8; wav::PARSE_LEN.min(e.size as usize)];
            if engine::read_full(&mut f, &mut head).is_ok() {
                files.push((e.name, head, e.size));
            }
        }
        let found: Vec<Found> = files.iter().map(|(file, head, size)| Found { file, head, size: *size }).collect();
        self.entries = recorder::list(&found);
        self.free_at = 0;
    }

    fn choose(&mut self, file: Option<String>) {
        if self.chosen == file {
            return;
        }
        if matches!(self.status.phase, Phase::Playing { .. }) {
            self.engine.send(Command::Stop);
        }
        self.chosen = file;
        self.cursor_ms = 0;
        self.rename = None;
        self.picture = None;
    }

    fn entry(&self) -> Option<&Entry> {
        let chosen = self.chosen.as_deref()?;
        self.entries.iter().find(|e| e.file == chosen)
    }

    /// Take what the sound thread did since the last frame.
    fn update(&mut self) {
        // while a command is on its way the status still tells of the time before it
        if self.engine.pending() {
            return;
        }
        let status = self.engine.status();
        if matches!(self.status.phase, Phase::Playing { .. }) && matches!(status.phase, Phase::Idle) {
            self.cursor_ms = status.left_at_ms;
        }
        if status.error.is_some() && status.error != self.status.error {
            self.error = String::from(status.error.unwrap_or_default());
        }
        let ended = !matches!(status.phase, Phase::Recording { .. });
        self.status = status;
        if ended {
            if let Some(file) = self.taking.take() {
                // empty when it could not start: then there is no such file and the choice stays
                self.reload();
                if self.entries.iter().any(|e| e.file == file) {
                    self.chosen = None;
                    self.choose(Some(file));
                }
            }
        }
    }

    fn record(&mut self) {
        if let Err(e) = fs::create_dir(&self.folder) {
            if !fs::exists(&self.folder) {
                self.error = e.explain("create", &self.folder);
                return;
            }
        }
        let file = recorder::new_name(local(settings::now_utc()), |name| fs::exists(&self.path(name)));
        self.rename = None;
        self.engine.send(Command::Record { path: self.path(&file), folder: self.folder.clone() });
        self.taking = Some(file);
    }

    fn play(&mut self) {
        match &self.status.phase {
            Phase::Playing { paused, .. } => self.engine.send(Command::Pause(!paused)),
            _ => {
                let Some(file) = self.chosen.clone() else { return };
                self.engine.send(Command::Play { path: self.path(&file), file, from_ms: self.cursor_ms });
            }
        }
    }

    fn act(&mut self, act: Act) {
        let recording = self.taking.is_some();
        self.error.clear();
        match act {
            Act::Record if !recording => self.record(),
            Act::Pause => {
                if let Phase::Recording { paused, .. } = self.status.phase {
                    self.engine.send(Command::Pause(!paused));
                }
            }
            Act::Stop => self.engine.send(Command::Stop),
            Act::Play if !recording => self.play(),
            Act::Rename if !recording => {
                if let Some(title) = self.entry().map(|e| e.title.clone()) {
                    self.rename = Some(title);
                    self.focus_rename = true;
                }
            }
            Act::Show if !recording => {
                if let Some(file) = self.chosen.as_deref() {
                    let shown = File::open(&self.path(file), Mode::Read).is_ok_and(|f| sys::show_in_files(&f));
                    if !shown {
                        self.error = String::from("Cannot show the file");
                    }
                }
            }
            Act::Delete if !recording && self.chosen.is_some() => self.confirm_delete = true,
            _ => {}
        }
    }

    fn finish_rename(&mut self) {
        let (Some(wanted), Some(current)) = (self.rename.clone(), self.chosen.clone()) else { return };
        let exists = |name: &str| fs::exists(&self.path(name));
        match recorder::rename_to(&wanted, &current, exists) {
            Ok(file) => {
                self.rename = None;
                if file == current {
                    return;
                }
                if matches!(self.status.phase, Phase::Playing { .. }) {
                    self.engine.send(Command::Stop);
                }
                match fs::rename(&self.path(&current), &self.path(&file)) {
                    Ok(()) => {
                        self.reload();
                        self.chosen = Some(file);
                        self.picture = None;
                    }
                    Err(e) => self.error = e.explain("rename", &current),
                }
            }
            Err(e) => {
                self.error = String::from(match e {
                    NameError::Empty => "The name is empty",
                    NameError::TooLong => "The name is too long",
                    NameError::BadCharacter => "Not allowed in a name",
                    NameError::Exists => "That name is taken",
                });
                self.focus_rename = true;
            }
        }
    }

    fn delete(&mut self) {
        let Some(file) = self.chosen.clone() else { return };
        let at = self.entries.iter().position(|e| e.file == file).unwrap_or(0);
        self.choose(None);
        match fs::trash(&self.path(&file)) {
            Ok(()) => self.reload(),
            Err(e) => self.error = e.explain("delete", &file),
        }
        let next = self.entries.get(at.min(self.entries.len().saturating_sub(1))).map(|e| e.file.clone());
        self.choose(next);
    }

    fn list(&mut self, ui: &mut Ui) {
        let mut items = Vec::new();
        if let (Some(file), Phase::Recording { ms, .. }) = (&self.taking, &self.status.phase) {
            let title = file.strip_suffix(".wav").unwrap_or(file);
            items.push(ListItem::new(Icon::None, title, &recorder::format_time(*ms)));
        }
        let live = items.len();
        items.extend(self.entries.iter().map(|e| ListItem::new(Icon::None, &e.title, &recorder::format_time(e.duration_ms))));
        let mut selected = if live > 0 { Some(0) } else { self.chosen.as_ref().and_then(|c| self.entries.iter().position(|e| &e.file == c)) };
        let event = ui.list(&items, &mut selected, FILL);
        if live > 0 {
            return;
        }
        let enter = ui.key_pressed().is_some_and(|k| k.code == key::ENTER);
        match event {
            ListEvent::Select(i) | ListEvent::Open(i) => {
                self.choose(self.entries.get(i).map(|e| e.file.clone()));
                if matches!(event, ListEvent::Open(_)) && !enter {
                    self.act(Act::Rename);
                }
            }
            ListEvent::None => {}
        }
        let (x, y, _) = ui.pointer();
        let area = ui.last_rect();
        if ui.clicked_right() && area.contains(x, y) {
            let row = (y - area.y + ui.list_scroll()) / theme::ROW_H;
            if let Some(file) = self.entries.get(row.max(0) as usize).map(|e| e.file.clone()) {
                self.choose(Some(file));
                self.menu = Some((x, y));
            }
        }
    }

    fn pane(&mut self, ui: &mut Ui) {
        let r = ui.place(ui.width_available(), ui.height_available());
        let cx = r.x + r.w / 2;
        let bottom = r.y + r.h - theme::CTRL_H - theme::SP5;
        let pair = cx - BUTTON_W - theme::SP2 / 2;
        let second = cx + theme::SP2 / 2;
        let inner = Rect { x: r.x + theme::SP5, y: r.y + r.h / 2 - WAVE_H / 2, w: r.w - 2 * theme::SP5, h: WAVE_H };
        let mut act = None;
        if let Phase::Recording { paused, ms, bytes, levels } = self.status.phase.clone() {
            let time = recorder::format_time(ms);
            let top = r.y + theme::SP5;
            centred(ui, Font::Large, cx, top, &time, false);
            if !paused {
                let left = cx - text_width(Font::Large, &time) / 2;
                ui.canvas().circle(left - theme::SP4, top + font_height(Font::Large) / 2, 5, theme::red());
            }
            let below = if paused { format!("Paused · {}", size::short(bytes)) } else { size::short(bytes) };
            centred(ui, Font::Small, cx, top + font_height(Font::Large) + theme::SP2, &below, true);
            wave(ui, inner, &levels, if paused { 0 } else { BARS });
            if button(ui, pair, bottom, if paused { "Resume" } else { "Pause" }, false) {
                act = Some(Act::Pause);
            }
            if button(ui, second, bottom, "Stop", false) {
                act = Some(Act::Stop);
            }
        } else if let Some(e) = self.entry().cloned() {
            if self.picture.as_ref().is_none_or(|p| p.file != e.file) {
                self.picture = picture_of(&self.path(&e.file), &e.file);
            }
            let top = r.y + theme::SP4;
            let width = r.w - 2 * theme::SP5;
            if let Some(mut name) = self.rename.take() {
                let mut enter = false;
                let focus = core::mem::take(&mut self.focus_rename);
                ui.region(Rect { x: inner.x, y: top, w: width, h: theme::CTRL_H }, |ui| {
                    if focus {
                        ui.autofocus();
                    }
                    enter = ui.text_input_w(&mut name, width).1;
                });
                self.rename = Some(name);
                if enter {
                    self.finish_rename();
                } else if ui.key_pressed().is_some_and(|k| k.code == key::ESC) {
                    self.rename = None;
                    self.error.clear();
                }
            } else {
                let title = ui::fit_text(Font::Bold, &e.title, width);
                ui.canvas().text(Font::Bold, inner.x, top + (theme::CTRL_H - font_height(Font::Bold)) / 2, &title, theme::fg());
            }
            let bytes = self.picture.as_ref().map_or(0, |p| p.bytes);
            let meta = match e.date.or_else(|| self.picture.as_ref().and_then(|p| p.written)) {
                Some(d) => format!("{:04}-{:02}-{:02} {:02}:{:02} · {}", d.year, d.month, d.day, d.hour, d.minute, size::short(bytes)),
                None => size::short(bytes),
            };
            ui.canvas().text(Font::Small, inner.x, top + theme::CTRL_H + theme::SP2, &meta, theme::text2());

            let (playing, paused, at) = match &self.status.phase {
                Phase::Playing { file, paused, ms } if *file == e.file => (true, *paused, *ms),
                _ => (false, false, self.cursor_ms),
            };
            let at = at.min(e.duration_ms);
            let lit = if e.duration_ms == 0 { 0 } else { (at * BARS as u64 / e.duration_ms) as usize };
            if let Some(p) = &self.picture {
                wave(ui, inner, &p.levels, lit);
            }
            // a click in the picture goes there
            if ui.area(inner).clicked && inner.w > 0 {
                let to = (ui.pointer().0 - inner.x).clamp(0, inner.w) as u64 * e.duration_ms / inner.w as u64;
                self.cursor_ms = to;
                if playing {
                    self.engine.send(Command::Seek(to));
                }
            }
            let under = inner.y + inner.h + theme::SP2;
            ui.canvas().text(Font::Small, inner.x, under, &recorder::format_time(at), theme::fg());
            let total = recorder::format_time(e.duration_ms);
            ui.canvas().text(Font::Small, inner.x + inner.w - text_width(Font::Small, &total), under, &total, theme::text2());
            if button(ui, pair, bottom, if playing && !paused { "Pause" } else { "Play" }, false) {
                act = Some(Act::Play);
            }
            if button(ui, second, bottom, "", true) {
                act = Some(Act::Record);
            }
        } else if button(ui, cx - BUTTON_W / 2, r.y + (r.h - theme::CTRL_H) / 2, "", true) {
            act = Some(Act::Record);
        }
        if let Some(act) = act {
            ui.blur();
            self.act(act);
        }
    }

    /// The shortcuts, for the times when no name is being typed.
    fn keys(&mut self, ui: &mut Ui) {
        if self.rename.is_some() || ui.modal_open() {
            return;
        }
        ui.grab_keyboard();
        let recording = self.taking.is_some();
        let pressed = ui.key_pressed().filter(|k| k.plain()).map(|k| k.code);
        let act = if ui.char_typed() == Some(' ') {
            Some(if recording { Act::Pause } else { Act::Record })
        } else {
            match pressed {
                Some(key::ENTER) => Some(Act::Play),
                Some(key::ESC) if recording || matches!(self.status.phase, Phase::Playing { .. }) => Some(Act::Stop),
                Some(key::DELETE | key::BACKSPACE) => Some(Act::Delete),
                Some(k) if k == key::F1 + 1 => Some(Act::Rename),
                _ => None,
            }
        };
        if let Some(act) = act {
            self.act(act);
        }
    }

    fn frame(&mut self, ui: &mut Ui) {
        ui.intercept_close(true);
        ui.menubar("Voice Recorder", &[ui::Menu::new("File")
            .item("Record", "Space")
            .item("Rename", "F2")
            .item("Show in Files", "")
            .item("Delete", "Delete")]);
        self.update();
        self.keys(ui);
        for (path, act) in [("File/Record", Act::Record), ("File/Rename", Act::Rename), ("File/Show in Files", Act::Show), ("File/Delete", Act::Delete)] {
            if ui.menu_item(path) {
                self.act(act);
            }
        }

        ui.edge_to_edge();
        ui.reserve_bottom(theme::STATUS_BAR_H);
        // both columns need the app, one after the other
        let app = RefCell::new(&mut *self);
        ui.columns(LIST_W, |ui| app.borrow_mut().list(ui), |ui| app.borrow_mut().pane(ui));
        let tall = ui.h - theme::STATUS_BAR_H;
        ui.canvas().fill(LIST_W, 0, theme::BORDER, tall, theme::line());

        if self.free_at == 0 || ui.now.wrapping_sub(self.free_at) >= 2000 {
            self.free_at = ui.now.max(1);
            // the folder may not exist before the first recording: then its home is asked
            let at = if fs::exists(&self.folder) { self.folder.clone() } else { sandbox::home_dir() };
            self.free = fs::disk_usage_at(&at).map(|(total, used)| total.saturating_sub(used));
        }
        let count = self.entries.len() + usize::from(matches!(self.status.phase, Phase::Recording { .. }));
        let left = if self.error.is_empty() { format!("{count} {}", if count == 1 { "recording" } else { "recordings" }) } else { self.error.clone() };
        let right = self.free.map_or(String::new(), |f| format!("{} free", size::disk(f)));
        ui.status_bar_parts(&left, &right, !self.error.is_empty());

        if ui.close_requested() {
            ui.close(); // dropping the engine writes the last header
        }

        if self.confirm_delete {
            let name = self.entry().map(|e| e.title.clone()).unwrap_or_default();
            match ui.dialog_danger("Delete recording?", &name, &["Cancel", "Delete"]) {
                Some(1) => {
                    self.confirm_delete = false;
                    self.delete();
                }
                Some(_) => self.confirm_delete = false,
                None => {}
            }
        }
        if let Some((x, y)) = self.menu {
            if let Some(chosen) = ui.popup_menu(x, y, &["Rename", "Show in Files", "Delete"]) {
                self.menu = None;
                if let Some(i) = chosen {
                    self.act([Act::Rename, Act::Show, Act::Delete][i.min(2)]);
                }
                ui.request_frame();
            }
        }

        if self.engine.pending() {
            ui.request_frame_in(10);
        } else if !matches!(self.status.phase, Phase::Idle) {
            ui.request_frame_in(if ui.minimized() { 500 } else { 50 });
        }
    }
}

pub fn run() {
    let mut app = App::new();
    ui::run("Voice Recorder", WINDOW_W, WINDOW_H, |ui| app.frame(ui));
}
