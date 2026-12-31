//! One folder shown to the user: what is in it and where one has been, the order and the view chosen for it,
//! the search filter and the selection, and the widgets that show these (sidebar, path bar, list and icons).
//! Files is built on it; a window that only chooses a file can be too. It knows nothing of what may be done
//! with the items: the program reads the selection and the events the view returns.
//!
//! A `place` is something that stands in the history like a folder but is not one (the Trash of Files): the
//! view only notes that it went there, and the program draws it.

use crate::previews::Previews;
use crate::files_rules::{self as rules, Kind, KEY_ICON_SIZE, KEY_SHOW_EXTENSIONS, KEY_SHOW_HIDDEN, KEY_SORT, KEY_VIEW};
use crate::fileinfo;
use crate::drives_rules::{within, Drive};
use alloc::collections::BTreeMap;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs::{self, Entry};
use meokit::gfx::{Color, Surface};
use meokit::grid_layout::GridSize;
use searchcore::Query;
use meokit::sandbox;
use meokit::settings;
use meokit::size;
use meokit::ui::{key, theme, GridItem, GridOptions, GridResponse, Icon, Key, Rect, Selection, TableEvent, Ui, FILL, MOD_ALT};

/// Folders of the home folder that get a row under Places when they exist.
const HOME_FOLDERS: [&str; 5] = ["Documents", "Downloads", "Music", "Pictures", "Videos"];
pub const EMPTY: &str = "This folder is empty";
/// Characters typed with less than this between them jump to one name.
const TYPING_MS: u32 = 900;
/// Width of the Modified column, in characters ("24 Dec 13:02").
const MODIFIED_COL_CELLS: i32 = 14;
/// Width of the Size column, in characters.
const SIZE_COL_CELLS: i32 = 10;

pub const COL_NAME: usize = 0;
pub const COL_SIZE: usize = 1;
pub const COL_MODIFIED: usize = 2;

pub const VIEW_LIST: i32 = 0;
pub const VIEW_ICONS: i32 = 1;

/// The home folder of the user the program runs as, where it exists; otherwise the root folder.
fn home_dir() -> String {
    let home = sandbox::home_dir();
    if !home.is_empty() && fs::stat(&home).map(|s| s.1).unwrap_or(false) {
        home
    } else {
        String::from("/")
    }
}

/// A symbolic link is shown as what it leads to, so that a link to a folder opens like one; `is_link` stays set.
/// What is done with an item goes by its path, so deleting, moving and copying still act on the link itself.
/// One that leads nowhere, or out of what the program may see, stays a file.
fn follow_links(dir: &str, list: &mut [Entry]) {
    for e in list.iter_mut().filter(|e| e.is_link) {
        if let Ok(m) = fs::followed_metadata(&fs::join(dir, &e.name)) {
            e.is_dir = m.is_dir;
            e.size = m.size;
        }
    }
}

/// When the folder at `dir` last changed: the folder itself, also when `dir` is a symbolic link to it.
fn changed(dir: &str) -> (i64, u32) {
    fs::modified(&fs::join(dir, ".")).unwrap_or_default()
}

/// A folder's change time as something to compare with later. The time is in whole seconds, so a second that
/// is not over may still get another change: such a time, and the unknown one (0, 0), never match.
fn settled(modified: (i64, u32)) -> (i64, u32) {
    if modified.0 + 2 > i64::from(settings::now_utc()) {
        (0, 0)
    } else {
        modified
    }
}

/// Where a view stands and how it looks: what a tab that is not shown keeps of its folder. No list of files.
#[derive(Clone)]
pub struct Place {
    pub dir: String,
    history: Vec<String>,
    hist_pos: usize,
    pub selected: Vec<String>,
    pub scroll: i32,
    view: (i32, i32, (usize, bool)),
    pub filter: String,
    /// The drive it was on is gone (`Folder::lose`).
    pub gone: bool,
}

impl Place {
    /// The drive mounted at `root` is gone: nothing on it is gone back to, and a view of it stays as "not
    /// there", whatever is mounted on that folder later.
    pub fn forget_under(&mut self, root: &str) {
        forget(&mut self.history, &mut self.hist_pos, root);
        self.gone |= within(&self.dir, root);
    }
}

/// Take the folders on `root` out of a history, keeping the position on the entry it was on or before it.
fn forget(history: &mut Vec<String>, pos: &mut usize, root: &str) {
    let before = history.iter().take(*pos + 1).filter(|d| within(d, root)).count();
    history.retain(|d| !within(d, root));
    *pos = pos.saturating_sub(before).min(history.len().saturating_sub(1));
}

/// The mount point of the drive `dir` is on, for a path under /volumes.
fn drive_root(dir: &str) -> Option<&str> {
    let name = dir.strip_prefix("/volumes/")?;
    Some(&dir[..dir.len() - name.len() + name.find('/').unwrap_or(name.len())])
}

pub struct Folder {
    pub dir: String,
    pub entries: Vec<Entry>,
    rows: Vec<Vec<String>>,
    /// The folder of each result, from the one shown; empty outside results and for its own items.
    notes: Vec<String>,
    /// While a search of the folders below is shown: the paths of what it found, from the folder shown
    /// ("photos/2026/a.png"). Such a path is the `name` of its entry, so what is done with an item goes by
    /// `dir` and `name` as for any other; what is shown of it is the last part, with the folder as a note.
    /// One that is gone (moved away, in the Trash) is not listed, and is again when an undone step brings it
    /// back.
    results: Option<Vec<String>>,
    /// When each listed entry last changed, by name, in seconds; an unknown time has no entry.
    times: BTreeMap<String, u32>,
    icons: Vec<Icon>,
    pub sel: Selection,
    /// The folder shown was on a drive that is gone: nothing is listed, and it is not read again.
    pub gone: bool,
    pub sort: (usize, bool),
    pub show_hidden: bool,
    pub show_extensions: bool,
    /// `VIEW_LIST` or `VIEW_ICONS`, and the icon size (0 small, 1 normal, 2 large).
    pub view: i32,
    pub icon_size: i32,
    /// The settings version the view choices were read at.
    pub settings_seen: u32,
    history: Vec<String>,
    hist_pos: usize,
    pub path_field: String,
    /// Give the path field, or the items, the keyboard at the next frame.
    pub focus_path: bool,
    pub focus_table: bool,
    /// A message about the last action, and whether it is an error; the free space of the drive.
    pub status: String,
    pub status_err: bool,
    pub free_text: String,
    /// What the search field holds: only entries whose name contains it are listed.
    pub filter: String,
    /// The user's home folder, read once.
    pub home: String,
    /// How many times a folder was read: what was learned of its files is older after another.
    pub read: u32,
    /// When the shown folder had last changed as it was read.
    stamp: (i64, u32),
    typed: String,
    typed_at: u32,
    /// The program's own place in the history, as (what stands for it, what the path field shows).
    place: Option<(&'static str, &'static str)>,
    /// Which files are listed, by name; folders always are. `None`: all of them.
    pub keep: Option<fn(&str) -> bool>,
    /// The same by endings ("srt,vtt"), for a list that a program gives (`Filter::Only`).
    pub endings: Option<&'static str>,
    /// What the views say when nothing is listed.
    pub empty_text: &'static str,
    /// The view went to the place since this was last taken.
    entered_place: bool,
}

impl Folder {
    /// `place`: see the module's description.
    pub fn new(place: Option<(&'static str, &'static str)>) -> Folder {
        Folder {
            dir: String::from("/"),
            entries: Vec::new(),
            rows: Vec::new(),
            notes: Vec::new(),
            results: None,
            times: BTreeMap::new(),
            icons: Vec::new(),
            sel: Selection::new(),
            gone: false,
            sort: (COL_NAME, false),
            show_hidden: false,
            show_extensions: true,
            view: VIEW_LIST,
            icon_size: 0,
            settings_seen: 0,
            history: Vec::new(),
            hist_pos: 0,
            path_field: String::from("/"),
            focus_path: false,
            focus_table: true,
            status: String::new(),
            status_err: false,
            free_text: String::new(),
            filter: String::new(),
            home: home_dir(),
            read: 0,
            stamp: (0, 0),
            typed: String::new(),
            typed_at: 0,
            place,
            keep: None,
            endings: None,
            empty_text: EMPTY,
            entered_place: false,
        }
    }

    /// Start at `path`: a folder, or a file, which opens its folder with the file selected.
    pub fn start(&mut self, path: &str) {
        match fs::stat(path) {
            Ok((_, false)) => {
                self.navigate(&fs::parent(path));
                self.select_name(fs::file_name(path));
            }
            _ => self.navigate(path),
        }
        if self.history.is_empty() {
            let err = self.status.clone();
            self.navigate("/");
            self.fail(err);
        }
    }

    /// Is the program's place shown instead of a folder?
    pub fn in_place(&self) -> bool {
        self.place.is_some_and(|p| p.0 == self.dir)
    }

    /// Did the view go to the place since the last call?
    pub fn take_entered_place(&mut self) -> bool {
        core::mem::take(&mut self.entered_place)
    }

    pub fn ok(&mut self, msg: String) {
        self.status = msg;
        self.status_err = false;
    }

    pub fn fail(&mut self, msg: String) {
        self.status = msg;
        self.status_err = true;
    }

    /// What is to be kept to show the view as it is again; `scroll`: that of its list.
    pub fn leave(&self, scroll: i32) -> Place {
        Place {
            dir: self.dir.clone(),
            history: self.history.clone(),
            hist_pos: self.hist_pos,
            selected: self.selected_names(),
            scroll,
            view: (self.view, self.icon_size, self.sort),
            filter: self.filter.clone(),
            gone: self.gone,
        }
    }

    /// A view of the folder shown that has not been anywhere else.
    pub fn new_place(&self, dir: &str) -> Place {
        let view = (self.view, self.icon_size, self.sort);
        Place { dir: String::from(dir), history: alloc::vec![String::from(dir)], hist_pos: 0, selected: Vec::new(), scroll: 0, view, filter: String::new(), gone: false }
    }

    /// Show what `leave` kept: the folder is read again. When it is gone, the nearest one above it that is
    /// there is shown, with the reason.
    pub fn enter(&mut self, place: &Place) {
        self.history = place.history.clone();
        self.hist_pos = place.hist_pos;
        (self.view, self.icon_size, self.sort) = place.view;
        self.settings_seen = settings::version(); // the tab's own view holds until a choice is made
        self.results = None;
        self.filter.clone_from(&place.filter);
        self.dir.clone_from(&place.dir); // the same folder, so that reading it keeps the filter
        if place.gone {
            return self.lose();
        }
        if self.load(&place.dir) {
            self.select_names(&place.selected);
        } else {
            let why = self.status.clone();
            let mut dir = place.dir.clone();
            while dir != "/" {
                dir = fs::parent(&dir);
                self.navigate(&dir);
                if self.dir == dir {
                    break;
                }
            }
            self.fail(why);
        }
        self.focus_table = true;
    }

    /// Read `dir` and show it. On failure the current folder stays and the error is shown.
    pub fn load(&mut self, dir: &str) -> bool {
        if let Some((place, title)) = self.place.filter(|p| p.0 == dir) {
            if self.dir != place {
                self.filter.clear();
            }
            self.dir = String::from(place);
            self.path_field = String::from(title);
            self.entries.clear();
            self.results = None;
            self.rows.clear();
            self.notes.clear();
            self.icons.clear();
            self.sel.clear();
            self.status.clear();
            self.status_err = false;
            self.entered_place = true;
            self.gone = false;
            return true;
        }
        // taken before the folder is read: a change made meanwhile is seen by the next `refresh`
        let stamp = settled(changed(dir));
        match fs::read_dir(dir) {
            Ok(mut list) => {
                if self.dir != dir {
                    self.filter.clear(); // the search belongs to the folder it was typed in
                }
                follow_links(dir, &mut list);
                self.sift(&mut list);
                self.dir = String::from(dir);
                self.path_field = self.dir.clone();
                self.times = list
                    .iter()
                    .filter_map(|e| {
                        let (seconds, _) = fs::followed_modified(&fs::join(dir, &e.name)).ok()?;
                        Some((e.name.clone(), u32::try_from(seconds).ok().filter(|&s| s > 0)?))
                    })
                    .collect();
                self.results = None;
                self.gone = false;
                self.entries = list;
                self.stamp = stamp;
                self.read = self.read.wrapping_add(1);
                self.sel.clear();
                self.status.clear();
                self.status_err = false;
                self.rebuild();
                self.free_text = match fs::disk_usage_at(dir) {
                    Some((total, used)) => format!("{} free", size::short(total.saturating_sub(used))),
                    None => String::new(),
                };
                true
            }
            Err(e) => {
                self.fail(e.explain("open", dir));
                self.path_field = self.dir.clone();
                false
            }
        }
    }

    /// Leave out of what was read what is not to be listed.
    fn sift(&self, list: &mut Vec<Entry>) {
        if !self.show_hidden {
            list.retain(|e| !rules::is_hidden(&e.name));
        }
        if let Some(keep) = self.keep {
            list.retain(|e| e.is_dir || keep(&e.name));
        }
        if let Some(endings) = self.endings {
            list.retain(|e| e.is_dir || meokit::chooserproto::has_ending(&e.name, endings));
        }
        let query = Query::new(&self.filter);
        if !query.is_empty() {
            let mut buffer = String::new();
            list.retain(|e| query.matches(&e.name, &mut buffer));
        }
    }

    /// Are the items those a search of the folders below found?
    pub fn searching(&self) -> bool {
        self.results.is_some()
    }

    /// The items listed now are the first results; more follow with `add_matches`.
    pub fn begin_results(&mut self) {
        self.results = Some(self.entries.iter().map(|e| e.name.clone()).collect());
        self.notes = alloc::vec![String::new(); self.entries.len()];
    }

    /// Forget the results. The list is stale until the folder is read again.
    pub fn end_results(&mut self) {
        self.results = None;
    }

    /// More results, by their paths from the folder shown: each goes to its place in the order of the list,
    /// and the selection stays on its items. True when the row the keyboard is on moved.
    pub fn add_matches(&mut self, names: &[String]) -> bool {
        if self.results.is_none() || names.is_empty() {
            return false;
        }
        let selected = self.selected_names();
        let cursor = self.sel.cursor;
        let on = cursor.and_then(|i| self.entries.get(i)).map(|e| e.name.clone());
        for name in names {
            if let Some((e, time)) = self.found_entry(name) {
                if let Some(time) = time {
                    self.times.insert(e.name.clone(), time);
                }
                self.entries.push(e);
            }
        }
        if let Some(results) = &mut self.results {
            results.extend_from_slice(names);
        }
        self.rebuild();
        self.select_names(&selected);
        let now = on.and_then(|n| self.entries.iter().position(|e| e.name == n));
        if now.is_some() {
            self.sel.cursor = now;
            self.sel.anchor = now;
        }
        now.is_some() && now != cursor
    }

    /// Something was made at `path` (a copy, a restored item): a result too, when it is below the folder
    /// shown and its name matches. It is listed by the next `reload`.
    pub fn found_also(&mut self, path: &str) {
        let query = Query::new(&self.filter);
        let Some(results) = &mut self.results else { return };
        let Some(name) = rules::below(&self.dir, path) else { return };
        if !results.iter().any(|n| n == name) && query.matches(fs::file_name(name), &mut String::new()) {
            results.push(String::from(name));
        }
    }

    /// `from` is now at `to`: the results at or below it keep their place under the new path.
    pub fn moved(&mut self, from: &str, to: &str) {
        let Some(results) = &mut self.results else { return };
        for name in results {
            let path = fs::join(&self.dir, name);
            if let Some(now) = rules::moved_path(&path, from, to) {
                if let Some(below) = rules::below(&self.dir, &now) {
                    *name = String::from(below);
                }
            }
        }
    }

    fn found_entry(&self, name: &str) -> Option<(Entry, Option<u32>)> {
        let path = fs::join(&self.dir, name);
        let m = fs::metadata(&path).ok()?;
        let mut e = [Entry { name: String::from(name), size: m.size, is_dir: m.is_dir, is_link: m.is_link, mode: m.mode }];
        follow_links(&self.dir, &mut e);
        let time = fs::followed_modified(&path).ok().and_then(|t| u32::try_from(t.0).ok()).filter(|&s| s > 0);
        let [e] = e;
        Some((e, time))
    }

    /// Look at the results again, without searching: rows of what is gone leave, the others show what is
    /// there now. The selection stays.
    fn reread_results(&mut self) {
        let keep = self.selected_names();
        let Some(results) = &self.results else { return };
        let found: Vec<(Entry, Option<u32>)> = results.iter().filter_map(|n| self.found_entry(n)).collect();
        self.times = found.iter().filter_map(|(e, t)| Some((e.name.clone(), (*t)?))).collect();
        self.entries = found.into_iter().map(|f| f.0).collect();
        self.rebuild();
        self.select_names(&keep);
    }

    /// Go to a folder and remember it in the back/forward history.
    pub fn navigate(&mut self, dir: &str) {
        let dir = if dir.len() > 1 { dir.trim_end_matches('/') } else { dir };
        let dir = if dir.is_empty() { "/" } else { dir };
        if self.load(dir) {
            self.history.truncate(self.hist_pos + 1);
            if self.history.last().map(|d| d.as_str()) != Some(dir) {
                self.history.push(String::from(dir));
                if self.history.len() > 64 {
                    self.history.remove(0);
                }
            }
            self.hist_pos = self.history.len().saturating_sub(1);
        }
    }

    pub fn back(&mut self) {
        if self.hist_pos > 0 {
            let d = self.history[self.hist_pos - 1].clone();
            if self.load(&d) {
                self.hist_pos -= 1;
                // the Trash and a folder are different widgets: the one shown now gets the keys
                self.focus_table = true;
            }
        }
    }

    pub fn forward(&mut self) {
        if self.hist_pos + 1 < self.history.len() {
            let d = self.history[self.hist_pos + 1].clone();
            if self.load(&d) {
                self.hist_pos += 1;
                self.focus_table = true;
            }
        }
    }

    pub fn up(&mut self) {
        if self.dir != "/" && !self.in_place() {
            let from = String::from(fs::file_name(&self.dir));
            let p = fs::parent(&self.dir);
            self.navigate(&p);
            self.select_name(&from);
        }
    }

    pub fn home(&mut self) {
        self.navigate(&home_dir());
    }

    /// Read the folder again because another program may have changed it: the window got the focus back, or
    /// an Archiver it started may have finished. Nothing is touched when the list is the same, so there is
    /// nothing to see; otherwise selection, scroll position and a name being typed stay.
    pub fn refresh(&mut self) {
        if self.gone {
            return;
        }
        if self.searching() {
            return self.reread_results();
        }
        // Nothing was added, renamed or removed (a save is a rename too): then there is nothing to read,
        // however long the list is. Without dates the folder is read and compared.
        let stamp = changed(&self.dir);
        if stamp != (0, 0) && stamp == self.stamp {
            return;
        }
        let Ok(mut list) = fs::read_dir(&self.dir) else { return };
        follow_links(&self.dir, &mut list);
        self.sift(&mut list);
        // both sorted the same way before they are compared
        let same = list.len() == self.entries.len() && {
            let mut names: Vec<(&str, u64, bool)> = list.iter().map(|e| (e.name.as_str(), e.size, e.is_dir)).collect();
            let mut shown: Vec<(&str, u64, bool)> = self.entries.iter().map(|e| (e.name.as_str(), e.size, e.is_dir)).collect();
            names.sort_unstable();
            shown.sort_unstable();
            names == shown
        };
        if same {
            self.stamp = settled(stamp);
            return;
        }
        let typed = core::mem::take(&mut self.path_field); // a path half typed stays
        self.reload();
        self.path_field = typed;
    }

    /// Read the folder again, keeping the selection (by name) where possible.
    pub fn reload(&mut self) {
        if self.gone {
            return;
        }
        if self.searching() && fs::stat(&self.dir).is_ok() {
            return self.reread_results();
        }
        let keep = self.selected_names();
        let (status, err) = (self.status.clone(), self.status_err);
        let d = self.dir.clone();
        if self.load(&d) {
            self.select_names(&keep);
            self.status = status;
            self.status_err = err;
        } else if drive_root(&d).is_some_and(|root| fs::stat(root).is_err()) {
            self.lose();
        } else if d != "/" {
            // the folder is gone (deleted from elsewhere): fall back to its parent
            let p = fs::parent(&d);
            self.navigate(&p);
        }
    }

    /// The drive of the folder shown is gone: keep its path and list nothing.
    pub fn lose(&mut self) {
        self.gone = true;
        self.results = None;
        self.filter.clear();
        self.entries.clear();
        self.rows.clear();
        self.notes.clear();
        self.icons.clear();
        self.sel.clear();
        self.status.clear();
        self.status_err = false;
        self.free_text.clear();
        self.path_field.clone_from(&self.dir);
        self.read = self.read.wrapping_add(1);
    }

    /// Nothing on `root` is gone back to any more (the drive there left).
    pub fn forget_under(&mut self, root: &str) {
        forget(&mut self.history, &mut self.hist_pos, root);
    }

    pub fn select_name(&mut self, name: &str) {
        match self.entries.iter().position(|e| e.name == name) {
            Some(i) => self.sel.set(i),
            None => self.sel.clear(),
        }
    }

    /// Select exactly the entries with these names (those that exist).
    pub fn select_names(&mut self, names: &[String]) {
        self.sel.clear();
        for (i, e) in self.entries.iter().enumerate() {
            if names.contains(&e.name) {
                self.sel.add(i);
                if self.sel.cursor.is_none() {
                    self.sel.cursor = Some(i);
                    self.sel.anchor = Some(i);
                }
            }
        }
    }

    /// Sort the entries (folders always first) and rebuild the table rows.
    pub fn rebuild(&mut self) {
        let (col, desc) = self.sort;
        let times = &self.times;
        self.entries.sort_by(|a, b| {
            let by_name = fs::lower(fs::file_name(&a.name)).cmp(&fs::lower(fs::file_name(&b.name)));
            let ord = match col {
                COL_SIZE => a.size.cmp(&b.size).then(by_name),
                COL_MODIFIED => times.get(&a.name).cmp(&times.get(&b.name)).then(by_name),
                _ => by_name,
            };
            b.is_dir.cmp(&a.is_dir).then(if desc { ord.reverse() } else { ord })
        });
        self.rows.clear();
        self.notes.clear();
        self.icons.clear();
        let now = settings::time_text_of(settings::now_utc()).unwrap_or_default();
        let entries = core::mem::take(&mut self.entries);
        for e in &entries {
            self.push_row(e, &now);
        }
        self.entries = entries;
    }

    fn push_row(&mut self, e: &Entry, now: &str) {
        let name = fs::file_name(&e.name);
        self.icons.push(if e.is_dir { folder_icon(&fs::join(&self.dir, &e.name), &self.home) } else { icon_of(name, false) });
        let shown = rules::display_name(name, e.is_dir, self.show_extensions);
        let modified = self
            .times
            .get(&e.name)
            .and_then(|&t| settings::time_text_of(t))
            .and_then(|t| fileinfo::list_time(&t, now))
            .unwrap_or_default();
        self.rows.push(alloc::vec![rules::drawn(shown), if e.is_dir { String::from("--") } else { size::short(e.size as u64) }, modified]);
        if self.results.is_some() {
            let folder = e.name.rfind('/').map_or("", |i| &e.name[..i]);
            self.notes.push(rules::drawn(folder));
        }
    }

    pub fn set_sort(&mut self, col: usize) {
        let keep = self.selected_names();
        self.sort = if self.sort.0 == col { (col, !self.sort.1) } else { (col, false) };
        self.rebuild();
        self.select_names(&keep);
        self.save_view();
    }

    /// Read the view choices from the settings; true when one of them changed (another window set it).
    pub fn read_view(&mut self) -> bool {
        self.settings_seen = settings::version();
        let columns = 3;
        let view = (
            settings::get_bool(KEY_SHOW_HIDDEN, false),
            settings::get_bool(KEY_SHOW_EXTENSIONS, true),
            rules::sort_from_setting(settings::get_int(KEY_SORT, 0), columns),
        );
        let shape = (settings::get_int(KEY_VIEW, VIEW_LIST).clamp(VIEW_LIST, VIEW_ICONS), settings::get_int(KEY_ICON_SIZE, 0).clamp(0, 2));
        let changed = view != (self.show_hidden, self.show_extensions, self.sort) || shape != (self.view, self.icon_size);
        (self.show_hidden, self.show_extensions, self.sort) = view;
        (self.view, self.icon_size) = shape;
        changed
    }

    pub fn save_view(&mut self) {
        settings::set_bool(KEY_SHOW_HIDDEN, self.show_hidden);
        settings::set_bool(KEY_SHOW_EXTENSIONS, self.show_extensions);
        settings::set_int(KEY_SORT, rules::sort_to_setting(self.sort));
        settings::set_int(KEY_VIEW, self.view);
        settings::set_int(KEY_ICON_SIZE, self.icon_size);
    }

    /// Hidden files on or off. What is no longer listed is no longer selected.
    pub fn toggle_hidden(&mut self) {
        self.show_hidden = !self.show_hidden;
        self.save_view();
        self.end_results(); // the search has to look again
        self.reload();
    }

    /// The selected entries, in the order they are listed.
    pub fn selected_entries(&self) -> Vec<&Entry> {
        self.sel.indices().into_iter().filter_map(|i| self.entries.get(i)).collect()
    }

    pub fn selected_names(&self) -> Vec<String> {
        self.selected_entries().into_iter().map(|e| e.name.clone()).collect()
    }

    /// The selected entry when exactly one is selected (Open and Rename work on one item).
    pub fn selected_entry(&self) -> Option<&Entry> {
        match self.selected_entries().as_slice() {
            [e] => Some(*e),
            _ => None,
        }
    }

    /// Is a name being typed to jump to it? Space then belongs to the name.
    pub fn typing(&self, now: u32) -> bool {
        !self.typed.is_empty() && now.wrapping_sub(self.typed_at) <= TYPING_MS
    }

    /// The tile of the entry at `i`.
    pub fn icon_of(&self, i: usize) -> Icon {
        self.icons.get(i).copied().unwrap_or(Icon::File)
    }

    /// Select the first entry whose name starts with what was typed recently.
    pub fn type_ahead(&mut self, c: char, now: u32) {
        if now.wrapping_sub(self.typed_at) > TYPING_MS {
            self.typed.clear();
        }
        self.typed_at = now;
        self.typed.extend(c.to_lowercase());
        let want = self.typed.clone();
        if let Some(i) = self.entries.iter().position(|e| fs::lower(fs::file_name(&e.name)).starts_with(&want)) {
            self.sel.set(i);
        }
    }

    /// The keys that move around, which every user of the view has: true when `k` was one.
    pub fn navigation_key(&mut self, k: &Key) -> bool {
        let alt = k.mods & MOD_ALT != 0;
        match k.code {
            key::BACKSPACE => self.up(),
            key::LEFT if alt => self.back(),
            key::RIGHT if alt => self.forward(),
            key::UP if alt => self.up(),
            key::ESC => self.sel.clear(),
            _ => return false,
        }
        true
    }

    /// Handle an event of the list or icon view that is only about looking; anything else is the program's.
    pub fn handle(&mut self, event: TableEvent, now: u32) -> TableEvent {
        match event {
            TableEvent::Select(_) => {
                self.status.clear();
                self.status_err = false;
            }
            TableEvent::Header(c) => self.set_sort(c),
            TableEvent::Char(c) => self.type_ahead(c, now),
            TableEvent::Key(k) if self.navigation_key(&k) => {}
            other => return other,
        }
        TableEvent::None
    }

    /// Back, forward, up, the path field and, `search` pixels wide, the search field, in an open toolbar.
    /// `tail` is the width of what the program puts after them, gaps included. True when the search changed; the
    /// program then reads again what is shown.
    pub fn nav_bar(&mut self, ui: &mut Ui, tail: i32, search: Option<i32>) -> bool {
        if ui.icon_button(Icon::Back, self.hist_pos > 0) {
            self.back();
        }
        if ui.icon_button(Icon::Forward, self.hist_pos + 1 < self.history.len()) {
            self.forward();
        }
        if ui.icon_button(Icon::Parent, self.dir != "/" && !self.in_place()) {
            self.up();
        }
        if self.focus_path {
            self.focus_path = false;
            ui.autofocus();
        }
        // the path field stretches; what follows it keeps its width at the right
        let in_place = self.in_place();
        let path_w = (ui.width_available() - search.unwrap_or(0) - tail).max(theme::SEARCH_W);
        let (_, enter) = ui.text_input_w(&mut self.path_field, path_w);
        if enter && !(in_place && self.place.is_some_and(|p| p.1 == self.path_field)) {
            let mut target = String::from(self.path_field.trim());
            // behind a symbolic link "." and ".." do not mean what the text says: show the folder they lead to
            if target.split('/').any(|name| name == "." || name == "..") {
                if let Ok(real) = fs::canonicalize(&target) {
                    target = real;
                }
            }
            match fs::stat(&target) {
                Ok((_, true)) => self.navigate(&target),
                Ok((_, false)) => {
                    // a file: show its folder with the file selected
                    self.navigate(&fs::parent(&target));
                    self.select_name(fs::file_name(&target));
                }
                Err(e) => {
                    self.fail(e.explain("open", &target));
                }
            }
            self.focus_table = true;
        }
        search.is_some_and(|w| ui.search_field_w(&mut self.filter, "Search", w).0)
    }

    /// The buttons that switch between the list and the icons, in an open toolbar.
    pub fn view_buttons(&mut self, ui: &mut Ui) {
        for (view, icon) in [(VIEW_LIST, Icon::ListView), (VIEW_ICONS, Icon::GridView)] {
            if ui.icon_button_toggled(icon, self.view == view) && self.view != view {
                self.view = view;
                self.save_view();
                self.focus_table = true;
                ui.reveal_selection();
            }
        }
    }

    /// The sidebar's rows: Places (the home folder, those of its usual folders that exist, then `extra`, each
    /// with where it leads), the pinned folders, each with whether it is there, and Devices: the volumes the
    /// root file system and then `drives`. A drive that is not mounted leads nowhere yet (`Sidebar::drives`).
    pub fn sidebar_rows(&self, extra: &[(&'static str, Color, Icon, &str)], pinned: &[(String, bool)], drives: &[Drive]) -> Sidebar {
        let mut targets: Vec<String> = Vec::new(); // the folder of each row ("" for a heading)
        let mut rows: Vec<(String, Color, Icon)> = Vec::new();
        let mut missing: Vec<bool> = Vec::new();
        let mut row = |rows: &mut Vec<(String, Color, Icon)>, label: &str, color: Color, icon: Icon, target: String, gone: bool| {
            rows.push((String::from(label), color, icon));
            targets.push(target);
            missing.push(gone);
        };
        row(&mut rows, "#Places", theme::yellow(), Icon::None, String::new(), false);
        row(&mut rows, "Home", theme::yellow(), Icon::Folder, self.home.clone(), false);
        let mut places = 1;
        for name in HOME_FOLDERS {
            let path = fs::join(&self.home, name);
            if fs::stat(&path).map(|s| s.1).unwrap_or(false) {
                let icon = folder_icon(&path, &self.home);
                row(&mut rows, name, theme::yellow(), icon, path, false);
                places += 1;
            }
        }
        for &(name, color, icon, target) in extra {
            row(&mut rows, name, color, icon, String::from(target), false);
            places += 1;
        }
        let mut pins = places + 1..places + 1;
        if !pinned.is_empty() {
            row(&mut rows, "#Pinned", theme::yellow(), Icon::None, String::new(), false);
            for (path, there) in pinned {
                let name = if path == "/" { "System" } else { fs::file_name(path) };
                row(&mut rows, &rules::drawn(name), theme::yellow(), folder_icon(path, &self.home), path.clone(), !there);
            }
            pins = places + 2..places + 2 + pinned.len();
        }
        row(&mut rows, "#Devices", theme::teal(), Icon::None, String::new(), false);
        row(&mut rows, "System", theme::teal(), Icon::System, String::from("/"), false);
        let mut rows_of_drives = Vec::new();
        for d in drives {
            rows_of_drives.push((rows.len(), (d.disk, d.part)));
            rows.push((rules::drawn(&d.label), theme::teal(), Icon::System));
            targets.push(d.at.clone().unwrap_or_default());
            missing.push(false);
        }
        // the row of the place the folder is in: the longest path that holds it
        let inside = |t: &str| !t.is_empty() && (self.dir == t || t == "/" || self.dir.starts_with(&format!("{}/", t)));
        let here = (0..targets.len()).filter(|&i| !missing[i] && inside(&targets[i])).max_by_key(|&i| targets[i].len()).unwrap_or(0);
        // a folder that is gone is on no row: each of them can be chosen
        let here = if self.gone { usize::MAX } else { here };
        Sidebar { rows, targets, missing, pins, drives: rows_of_drives, last_place: places, here }
    }

    /// Go where a chosen sidebar row leads.
    pub fn choose(&mut self, sidebar: &Sidebar, row: usize) {
        if let Some(t) = sidebar.targets.get(row).filter(|t| !t.is_empty()) {
            self.navigate(t);
        }
        self.focus_table = true;
    }

    /// The names as the icons show them, with `faded` ones dim; `rename` puts a name field in that cell. With
    /// `previews`, files that have a thumbnail show it.
    pub fn icons(&mut self, ui: &mut Ui, faded: &[bool], rename: Option<(usize, &mut String)>, previews: Option<&mut Previews>) -> GridResponse {
        let items: Vec<GridItem> = self
            .rows
            .iter()
            .zip(&self.icons)
            .zip(faded)
            .map(|((row, &icon), &dim)| GridItem { name: &row[0], icon, dim })
            .collect();
        let mut opts = GridOptions::new(GridSize::from_setting(self.icon_size));
        opts.empty = Some(self.empty_text);
        opts.rename = rename;
        let entries = &self.entries;
        let mut thumbnail = previews.map(|previews| {
            move |surf: &mut Surface, i: usize, tile: Rect, under: Color| {
                entries.get(i).is_some_and(|e| !e.is_dir && previews.draw(surf, &e.name, e.size, tile, under))
            }
        });
        opts.picture = thumbnail.as_mut().map(|f| f as &mut dyn FnMut(&mut Surface, usize, Rect, Color) -> bool);
        ui.icon_grid(&items, &mut self.sel, opts, FILL)
    }

    /// Is the icon view shown? An empty folder is shown by it in either view.
    pub fn shows_icons(&self) -> bool {
        self.view == VIEW_ICONS || self.entries.is_empty()
    }

    /// The list with its columns.
    pub fn list(&mut self, ui: &mut Ui, faded: &[bool]) -> TableEvent {
        let all = [("Name", FILL, false), ("Size", SIZE_COL_CELLS * theme::CELL_W, true), ("Modified", MODIFIED_COL_CELLS * theme::CELL_W, false)];
        // the column is left out while no listed time is known: no date is invented
        let cols = if self.times.is_empty() { &all[..2] } else { &all[..] };
        // the default order has no sort mark: it shows once the user sorts otherwise
        let mark = (self.sort != (COL_NAME, false)).then_some(self.sort);
        ui.dim_rows(faded);
        ui.row_notes(&self.notes);
        ui.table_multi(cols, &self.rows, &self.icons, &mut self.sel, mark, FILL)
    }

    /// "7 items, 1 selected (4.1K)"
    pub fn counts(&self) -> String {
        let n = self.entries.len();
        let chosen = self.selected_entries();
        let mut text = format!("{} item{}", n, plural(n));
        if !chosen.is_empty() {
            let bytes: u64 = chosen.iter().filter(|e| !e.is_dir).map(|e| e.size as u64).sum();
            text.push_str(&format!(", {} selected", chosen.len()));
            // what is inside a folder is not counted, so a size would mislead
            if !chosen.iter().any(|e| e.is_dir) {
                text.push_str(&format!(" ({})", size::short(bytes)));
            }
        }
        text
    }
}

pub struct Sidebar {
    rows: Vec<(String, Color, Icon)>,
    pub targets: Vec<String>,
    /// The rows of pinned folders that are not there.
    pub missing: Vec<bool>,
    /// The rows of the pinned folders.
    pub pins: core::ops::Range<usize>,
    /// The last row of Places.
    pub last_place: usize,
    /// The row of where the view is.
    pub here: usize,
    /// The rows of the drives, each with its disk and partition.
    pub drives: Vec<(usize, (u32, u32))>,
}

impl Sidebar {
    /// The rows as `Ui::sidebar_tiles` takes them.
    pub fn tiles(&self) -> Vec<(&str, Color, Icon)> {
        self.rows.iter().map(|r| (r.0.as_str(), r.1, r.2)).collect()
    }
}

fn plural(n: usize) -> &'static str {
    if n == 1 {
        ""
    } else {
        "s"
    }
}

/// The icon of the folder at `path`: the user's own Documents, Downloads, Music, Pictures and Videos have
/// their own, every other folder is plain.
pub fn folder_icon(path: &str, home: &str) -> Icon {
    match rules::home_folder(path, home) {
        Some("Documents") => Icon::DocumentsFolder,
        Some("Downloads") => Icon::DownloadsFolder,
        Some("Music") => Icon::MusicFolder,
        Some("Pictures") => Icon::PicturesFolder,
        Some("Videos") => Icon::VideosFolder,
        _ => Icon::Folder,
    }
}

/// The icon of a file or folder, by its name. A folder that has a path gets `folder_icon` instead.
pub fn icon_of(name: &str, is_dir: bool) -> Icon {
    if is_dir {
        return Icon::Folder;
    }
    let ext = name.rfind('.').map(|i| name[i + 1..].to_ascii_lowercase()).unwrap_or_default();
    match ext.as_str() {
        "mp4" | "mkv" | "avi" | "mov" | "webm" => return Icon::Video,
        "pdf" => return Icon::Pdf,
        "c" | "h" | "rs" | "py" | "sh" | "js" | "json" | "toml" | "html" | "css" => return Icon::Code,
        _ => {}
    }
    match rules::kind(name) {
        Kind::Package => Icon::Package,
        Kind::Picture => Icon::Picture,
        Kind::Archive => Icon::Archive,
        Kind::Music => Icon::Music,
        Kind::Text => Icon::Text,
        Kind::Other => Icon::File,
    }
}
