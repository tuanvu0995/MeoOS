//! Quick search (docs/ui/search.md): a box over the desktop that finds apps, settings pages and the files of the
//! signed-in user by name. The display server starts it on its shortcut and asks it to close; the box ends
//! itself on Esc, when it loses the keyboard and after opening what was chosen. Nothing stays behind it.
#![no_std]
#![no_main]
extern crate alloc;

mod open;
mod view;

use alloc::string::String;
use alloc::vec::Vec;

use searchcore::present::{self, size};
use searchcore::{search, Folders, Hit, Index, Limits, Query};
use meokit::ui::{self, key, Ui};
use meokit::{fs, sandbox, sys, win};

/// Result rows at most.
const ROWS: usize = 8;
/// What one frame may spend on listing folders, so that a key pressed meanwhile is not kept waiting.
const SCAN_MS: u32 = 8;

/// The folders of the file system, as the scan reads them. A link is listed as a file and not followed, and a
/// folder that cannot be read has no entries.
struct Disk;

impl Folders for Disk {
    fn list(&mut self, path: &str, entry: &mut dyn FnMut(&str, bool)) {
        for e in fs::read_dir(path).unwrap_or_default() {
            entry(&e.name, e.is_dir);
        }
    }
}

struct Search {
    fixed: open::Fixed,
    home: String,
    /// The names below the home folder; `None` when the user has no home folder.
    files: Option<Index>,
    scanning: bool,
    text: String,
    /// What `hits` were found for: the text and the number of names known then.
    found_for: (String, usize),
    hits: Vec<Hit>,
    selected: usize,
    /// The text field has been given the keyboard (once, in the first frame).
    typing: bool,
}

impl Search {
    fn new() -> Self {
        let home = sandbox::home_dir();
        let files = (!home.is_empty()).then(|| Index::new(&home, Limits::default()));
        Search {
            fixed: open::Fixed::load(),
            home,
            scanning: files.is_some(),
            files,
            text: String::new(),
            found_for: (String::new(), 0),
            hits: Vec::new(),
            selected: 0,
            typing: false,
        }
    }

    fn scan(&mut self) {
        let Some(files) = &mut self.files else { return };
        let start = sys::now_ms();
        while self.scanning && sys::now_ms().wrapping_sub(start) < SCAN_MS {
            self.scanning = files.step(&mut Disk, 1);
        }
    }

    fn find(&mut self) {
        let known = self.files.as_ref().map_or(0, Index::len);
        if self.found_for.0 == self.text && self.found_for.1 == known {
            return;
        }
        if self.found_for.0 != self.text {
            self.selected = 0;
        }
        self.found_for = (self.text.clone(), known);
        let query = Query::new(&self.text);
        let empty = Index::new("/", Limits::default());
        self.hits = search(&query, &self.fixed.entries, self.files.as_ref().unwrap_or(&empty), ROWS);
        self.selected = self.selected.min(self.hits.len().saturating_sub(1));
    }

    /// True when the line "No results" is due: something was typed, nothing fits and every folder was read.
    fn no_results(&self) -> bool {
        self.hits.is_empty() && !self.scanning && !Query::new(&self.text).is_empty()
    }

    /// Open row `i`; `folder_of`: for a file, the folder that holds it instead. Closes the box when it opened.
    fn activate(&mut self, ui: &mut Ui, i: usize, folder_of: bool) {
        if self.hits.get(i).is_some_and(|hit| open::open(&self.fixed, hit, folder_of)) {
            ui.request_close();
        }
    }

    fn frame(&mut self, ui: &mut Ui) {
        if !ui.focused {
            return ui.request_close();
        }
        // read before the text field, which takes Enter for itself
        let pressed = ui.key_pressed();
        if !core::mem::replace(&mut self.typing, true) {
            ui.autofocus();
        }
        ui.edge_to_edge();
        view::background(ui);
        view::field(ui, &mut self.text);
        self.scan();
        self.find();
        if let Some(k) = pressed {
            match k.code {
                key::ESC => return ui.request_close(),
                key::UP => self.selected = self.selected.saturating_sub(1),
                key::DOWN => self.selected = (self.selected + 1).min(self.hits.len().saturating_sub(1)),
                key::ENTER => self.activate(ui, self.selected, k.ctrl()),
                _ => {}
            }
        }
        if let Some(i) = view::rows(ui, &self.fixed, &self.hits, self.selected, &self.home) {
            self.activate(ui, i, false);
        }
        let no_results = self.no_results();
        if no_results {
            view::no_results(ui);
        }
        ui.resize_window(size::WIDTH, present::height(&self.hits, &self.fixed.entries, no_results));
        if self.scanning {
            ui.request_frame();
        }
    }
}

fn run(_args: Vec<String>) {
    let (screen_w, _) = win::screen_size();
    let window = win::create(&win::Opts {
        title: "Quick Search",
        pos: Some(((screen_w - size::WIDTH) / 2, size::TOP)),
        size: (size::WIDTH, present::height(&[], &[], false)),
        flags: win::OVERLAY | win::FRAMELESS | win::NO_CHIP,
    });
    let Some(window) = window else { return };
    let mut state = Search::new();
    ui::attach(window, true, |ui| state.frame(ui));
}

meokit::app!(run);
