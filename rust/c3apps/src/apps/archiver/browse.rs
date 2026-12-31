//! The window that shows what is in an archive: toolbar (up, path, Extract, Extract all), table, status bar.

use super::job::{self, Job, Report};
use super::listing::{self, Item, Row};
use super::window;
use crate::arcfs;
use crate::arcpath;
use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;
use archive::{safe_path, Error, Kind, Reader, MAX_NAME};
use core::ffi::{c_char, c_int};
use meokit::gfx::{text_width, Font};
use meokit::ui::{self, key, theme, Icon, Selection, TableEvent, Ui, FILL};
use meokit::{size, sys};

/// The most entries listed, so that a hostile archive cannot use up the memory.
const MAX_ITEMS: usize = 100_000;
/// A job that takes longer than this gets a window with its progress.
pub const QUIET_MS: u32 = 1000;
/// A slice of work between two looks at the input.
const SLICE_MS: u32 = 40;
/// Size and time share one column: the design sets them one character apart, closer than two columns of the
/// toolkit's table can be. The size takes five characters, the time twelve.
const DETAILS_W: i32 = 23 * theme::CELL_W + 2 * theme::CELL_PAD;

extern "C" {
    // user/include/c3os.h
    fn time_format(buf: *mut c_char, n: usize, t: u32, utc: bool) -> c_int;
}

/// A time as `24 Dec 14:04` in the local zone; empty when unknown.
fn date(mtime: Option<i64>) -> String {
    let Some(t) = mtime.and_then(|t| u32::try_from(t).ok()).filter(|&t| t > 0) else { return String::new() };
    let mut buf = [0u8; 48];
    let n = unsafe { time_format(buf.as_mut_ptr() as *mut c_char, buf.len(), t, false) };
    let text = buf.get(..n.max(0) as usize).and_then(|b| core::str::from_utf8(b).ok());
    listing::short_date(text.unwrap_or(""))
}

struct Browser {
    path: String,
    /// The archive being read; `None` once it was listed.
    reader: Option<Reader<'static>>,
    items: Vec<Item>,
    /// The folder shown, empty at the top, and the text of the path field.
    folder: String,
    field: String,
    rows: Vec<Row>,
    cells: Vec<Vec<String>>,
    icons: Vec<Icon>,
    sel: Selection,
    archive_size: String,
    /// Until the first frame has given the table the keyboard.
    fresh: bool,
    /// A running job and when it began.
    job: Option<(Job, u32)>,
    /// A message still to be shown.
    report: Option<Report>,
}

impl Browser {
    fn go(&mut self, folder: String) {
        self.folder = folder;
        self.sel.clear();
        self.rebuild();
    }

    fn rebuild(&mut self) {
        self.field = format!("{}/{}", arcpath::name_of(&self.path), self.folder);
        self.rows = listing::rows(&self.items, &self.folder);
        self.cells = self
            .rows
            .iter()
            .map(|r| {
                let size = r.size.map_or(String::from("--"), size::short);
                vec![r.name.clone(), format!("{size:>5} {}", date(r.mtime))]
            })
            .collect();
        self.icons = self.rows.iter().map(|r| crate::folder::icon_of(&r.name, r.is_dir)).collect();
    }

    /// Lists a slice of the archive.
    fn read(&mut self) {
        let Some(reader) = &mut self.reader else { return };
        let start = sys::now_ms();
        let failure = loop {
            // past the data of the entry before, a buffer at a time
            let next = reader.skip().and_then(|there| if there { reader.next_entry().map(Some) } else { Ok(None) });
            match next {
                Ok(Some(Some(entry))) => {
                    if self.items.len() == MAX_ITEMS {
                        break Some(Error::TooMany("entries"));
                    }
                    let is_dir = entry.kind == Kind::Dir;
                    // what could not be extracted is not offered
                    if let (Ok(path), Kind::File | Kind::Dir) = (safe_path(&entry.name, MAX_NAME), entry.kind) {
                        self.items.push(Item { path, is_dir, size: entry.size, mtime: entry.mtime });
                    }
                }
                Ok(Some(None)) => break None,
                Ok(None) => {}
                Err(e) => break Some(e),
            }
            if sys::now_ms().wrapping_sub(start) >= SLICE_MS {
                return;
            }
        };
        self.reader = None;
        if let Some(e) = failure {
            let title = format!("Could not read {}", arcpath::name_of(&self.path));
            self.report = Some(Report { title, message: job::sentence(&e) });
        }
        self.rebuild();
    }

    /// Starts extracting: the chosen rows of the folder shown, or everything.
    fn extract(&mut self, chosen: bool) {
        let (within, only) = if chosen {
            let names = self.sel.indices().into_iter().filter_map(|i| self.rows.get(i)).map(|r| r.name.clone());
            (self.folder.as_str(), names.collect())
        } else {
            ("", Vec::new())
        };
        match Job::extract(&self.path, within, only) {
            Ok(job) => self.job = Some((job, sys::now_ms())),
            Err(report) => self.report = Some(report),
        }
    }

    /// Runs the job: quietly at first, in a window of its own when it takes long.
    fn work(&mut self, ui: &mut Ui) {
        if let Some((job, began)) = &mut self.job {
            if sys::now_ms().wrapping_sub(*began) < QUIET_MS {
                if let Some(report) = job.run(SLICE_MS) {
                    self.report = report;
                    self.job = None;
                }
                ui.request_frame();
            } else if let Some((mut job, _)) = self.job.take() {
                self.report = window::progress(Some(ui), &mut job);
                ui.request_frame();
            }
        }
        if let Some(report) = self.report.take() {
            window::message(Some(ui), &report);
            ui.request_frame();
        }
    }

    fn status(&self) -> String {
        let chosen = self.sel.indices();
        let mut text = listing::counted(self.rows.len() as u64, "item");
        if !chosen.is_empty() {
            let bytes = chosen.iter().filter_map(|&i| self.rows.get(i)?.size).fold(0, u64::saturating_add);
            text = format!("{text}, {} selected ({})", chosen.len(), size::short(bytes));
        }
        text
    }
}

fn frame(ui: &mut Ui, b: &mut Browser) {
    ui.menubar("Archiver", &[]);
    ui.edge_to_edge();
    ui.reserve_bottom(theme::STATUS_H + theme::BORDER);
    let ready = b.job.is_none();
    let chosen = b.sel.count() > 0;
    let (mut up, mut some, mut all, mut entered) = (false, false, false, false);
    ui.toolbar(|ui| {
        up = ui.icon_button(Icon::Parent, true);
        // the path field takes what the two buttons leave
        let button = |label| text_width(Font::Small, label) + 2 * (theme::BTN_PAD + theme::BORDER) + theme::ROW_GAP;
        let width = ui.width_available() - button("Extract") - button("Extract all");
        entered = ui.text_input_w(&mut b.field, width).1;
        some = ui.tool_button_enabled("Extract", ready && chosen);
        all = ui.primary_button_enabled("Extract all", ready);
    });
    let columns = [("Name", FILL, false), (" Size Modified", DETAILS_W, false)];
    if core::mem::take(&mut b.fresh) {
        ui.autofocus();
    }
    let mut open = None;
    match ui.table_multi(&columns, &b.cells, &b.icons, &mut b.sel, None, FILL) {
        TableEvent::Open(i) => open = b.rows.get(i).filter(|r| r.is_dir).map(|r| r.name.clone()),
        TableEvent::Key(k) if k.code == key::BACKSPACE => up = true,
        _ => {}
    }
    let right = ui::fit_text(Font::Small, &b.archive_size, ui.w / 2);
    let left = if b.reader.is_some() { String::from("Reading...") } else { b.status() };
    ui.status_bar_parts(&left, &right, false);

    if let Some(name) = open {
        b.go(meokit::fs::join(&b.folder, &name).trim_start_matches('/').into());
        ui.request_frame();
    } else if up && !b.folder.is_empty() {
        b.go(listing::parent(&b.folder).into());
        ui.request_frame();
    } else if entered {
        // a folder typed into the path field, with or without the archive's name in front
        let typed = b.field.strip_prefix(arcpath::name_of(&b.path)).unwrap_or(&b.field);
        let folder = String::from(typed.trim_matches('/'));
        let known = folder.is_empty() || !listing::rows(&b.items, &folder).is_empty();
        b.go(if known { folder } else { b.folder.clone() });
        ui.request_frame();
    } else if some || all {
        b.extract(some);
        ui.request_frame();
    }
    if b.reader.is_some() {
        b.read();
        ui.request_frame();
    }
    b.work(ui);
}

/// Opens the window for the archive at the absolute `path`. The exit code.
pub fn run(path: &str) -> i32 {
    let name = arcpath::name_of(path);
    let reader = match job::open(path) {
        Ok(reader) => reader,
        Err(e) => {
            let title = format!("Could not open {name}");
            window::message(None, &Report { title, message: job::sentence(&e) });
            return 1;
        }
    };
    let archive_size = arcfs::stat(path).ok().flatten().map_or(String::new(), |info| size::short(info.size));
    let mut b = Browser {
        path: String::from(path),
        reader: Some(reader),
        items: Vec::new(),
        folder: String::new(),
        field: String::new(),
        rows: Vec::new(),
        cells: Vec::new(),
        icons: Vec::new(),
        sel: Selection::new(),
        archive_size,
        fresh: true,
        job: None,
        report: None,
    };
    b.rebuild();
    ui::run(name, 620, 254, |ui| frame(ui, &mut b));
    if let Some((job, _)) = &mut b.job {
        job.cancel();
    }
    0
}
