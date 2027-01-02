//! Files: the search box also looks in the folders below the one shown (docs/ui/search.md, "Search in Files").
//! The open folder is filtered at once; a moment after the last key the walk of quick search (`searchcore`)
//! starts, a slice in every frame, and its matches follow as rows. Nothing is indexed or kept afterwards.

use super::*;
use crate::folder::EMPTY;
use meokit::disks;
use searchcore::{Finder, Folders, Limits, Query};

/// How long after the last key the folders below are searched.
const START_MS: u32 = 200;
/// What one frame may spend on them, so that a key pressed meanwhile is not kept waiting.
const SLICE_MS: u32 = 8;
/// Matches listed at most.
const MAX_MATCHES: usize = 1000;
/// Fewer characters than this only filter the open folder.
const MIN_CHARS: usize = 2;
/// How often at most new matches are put into the list: rows that move all the time cannot be pointed at.
const LIST_MS: u32 = 300;

/// The folders as the walk reads them: links are not followed, other drives and Trashes are not entered, and
/// a folder that cannot be read has no entries.
struct Disk {
    root: String,
    /// `root` without links on the way, to compare with mount points.
    real: String,
    home: String,
    mounts: Vec<String>,
}

impl Disk {
    fn new(root: &str, home: &str) -> Disk {
        Disk {
            root: String::from(root),
            real: fs::canonicalize(root).unwrap_or_else(|_| String::from(root)),
            home: String::from(home),
            mounts: disks::volumes().into_iter().map(|v| v.at).collect(),
        }
    }
}

impl Folders for Disk {
    fn list(&mut self, path: &str, entry: &mut dyn FnMut(&str, bool)) {
        if let Some(below) = rules::below(&self.root, path) {
            let real = fs::join(&self.real, below);
            if rules::search_skips(&real, &self.home, self.mounts.iter().map(String::as_str)) {
                return;
            }
        }
        for e in fs::read_dir(path).unwrap_or_default() {
            entry(&e.name, e.is_dir);
        }
    }
}

#[derive(Default)]
pub(super) struct Search {
    /// The walk under way.
    walk: Option<(Finder, Disk)>,
    /// What the walk, under way or over, was started for: the text, hidden files and the reading of the
    /// folder. Another of these needs another walk.
    of: Option<(String, bool, u32)>,
    pub(super) typed_at: u32,
    /// The selection and scroll place from before something was typed.
    pub(super) before: Option<(Vec<String>, i32)>,
    /// The selection and scroll place of results that are being searched for again (a tab that is shown again).
    pub(super) restore: Option<(Vec<String>, i32)>,
    /// Matches found and not yet listed, and when the list last got some.
    found: Vec<String>,
    listed_at: u32,
    /// There are more matches than are listed.
    more: bool,
}

impl Search {
    pub(super) fn stop(&mut self) {
        self.walk = None;
        self.of = None;
        self.found.clear();
    }
}

impl State {
    /// The text of the search field has changed; `was_empty`: it held nothing before.
    pub(super) fn search_changed(&mut self, ui: &mut Ui, was_empty: bool) {
        if was_empty && !self.folder.filter.is_empty() {
            self.search.before = Some((self.folder.selected_names(), ui.list_scroll()));
        }
        self.search.stop();
        self.search.restore = None;
        self.search.typed_at = ui.now;
        self.folder.end_results();
        self.folder.reload();
        if self.folder.filter.is_empty() {
            if let Some((names, scroll)) = self.search.before.take() {
                self.folder.select_names(&names);
                ui.set_list_scroll(scroll);
            }
        }
        ui.request_frame();
    }

    /// Is Escape, pressed in this frame, for the search? Asked before the widgets and dialogs see it.
    pub(super) fn escape_ends_search(&self, ui: &Ui) -> bool {
        !self.folder.filter.is_empty()
            && !self.folder.in_place()
            && self.modal == Modal::None
            && !ui.modal_open()
            && !self.preview.is_open()
            && matches!(ui.key_pressed(), Some(k) if k.code == key::ESC)
    }

    /// Empty the search field and show the folder as it was.
    pub(super) fn end_search(&mut self, ui: &mut Ui) {
        self.folder.filter.clear();
        self.search_changed(ui, false);
    }

    /// In every frame, before the items are drawn: start the walk when it is due and carry it on.
    pub(super) fn follow_search(&mut self, ui: &mut Ui) {
        if self.folder.filter.is_empty() || self.folder.in_place() || self.missing.is_some() {
            self.search.stop();
            if self.folder.filter.is_empty() {
                self.search.before = None; // the folder was left
                self.folder.empty_text = EMPTY;
            }
            return;
        }
        let mut waiting = false;
        let of = (self.folder.filter.clone(), self.folder.show_hidden, self.folder.read);
        if self.search.of.as_ref() != Some(&of) {
            self.search.stop();
            if self.folder.filter.trim().chars().count() >= MIN_CHARS {
                let since = ui.now.wrapping_sub(self.search.typed_at);
                if since < START_MS {
                    ui.request_frame_in(START_MS - since);
                    waiting = true;
                } else {
                    self.folder.begin_results();
                    let limits = Limits { hidden: self.folder.show_hidden, ..Limits::default() };
                    let left = MAX_MATCHES.saturating_sub(self.folder.entries.len());
                    let finder = Finder::new(&self.folder.dir, Query::new(&self.folder.filter), limits, left);
                    self.search.walk = Some((finder, Disk::new(&self.folder.dir, &self.folder.home)));
                    self.search.of = Some(of);
                    self.search.more = false;
                    // the first ones are listed as soon as they are there
                    self.search.listed_at = ui.now.wrapping_sub(LIST_MS);
                }
            }
        }
        if let Some((finder, disk)) = &mut self.search.walk {
            let start = sys::now_ms();
            let mut going = true;
            while going && sys::now_ms().wrapping_sub(start) < SLICE_MS {
                let (dir, found) = (&self.folder.dir, &mut self.search.found);
                going = finder.step(disk, &mut |path| found.extend(rules::below(dir, path).map(String::from)));
            }
            if !going {
                self.search.more = finder.more();
                self.search.walk = None;
            }
            if !going || ui.now.wrapping_sub(self.search.listed_at) >= LIST_MS {
                let found = core::mem::take(&mut self.search.found);
                if !found.is_empty() {
                    self.search.listed_at = ui.now;
                    self.reveal_new |= self.folder.add_matches(&found);
                }
            }
            if !going {
                if let Some((names, scroll)) = self.search.restore.take().filter(|_| self.folder.sel.count() == 0) {
                    self.folder.select_names(&names);
                    ui.set_list_scroll(scroll);
                }
            }
            ui.request_frame();
        }
        let running = waiting || self.search.walk.is_some();
        self.folder.empty_text = if running { "" } else { "Nothing found" };
    }

    /// The counts of the status bar; of results: "12 found", and that the search goes on.
    pub(super) fn counts(&self) -> String {
        let counts = self.folder.counts();
        if !self.folder.searching() {
            return counts;
        }
        let n = self.folder.entries.len();
        let more = if self.search.more { "+" } else { "" };
        let selected = counts.find(", ").map_or("", |at| &counts[at..]);
        let going = if self.search.walk.is_some() { ", searching..." } else { "" };
        format!("{}{} found{}{}", n, more, selected, going)
    }

    /// "Show in folder": go to the folder of a result, with the item selected.
    pub(super) fn show_in_folder(&mut self, path: &str) {
        self.folder.filter.clear();
        self.folder.end_results();
        self.folder.navigate(&fs::parent(path));
        self.folder.select_name(fs::file_name(path));
        self.reveal_new = true;
    }

    /// "Refresh": the folder is read again, and searched again when something is searched for.
    pub(super) fn refresh_now(&mut self) {
        self.folder.end_results();
        self.folder.reload();
        self.folder.ok(String::from("Refreshed"));
    }
}
