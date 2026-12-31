//! What is on the desktop and where each icon stands.

use super::shortcuts;
use crate::desktop::grid::{Cell, Grid};
use crate::desktop::positions::Positions;
use crate::desktop::shortcut::{self, Target};
use crate::files_rules;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs;
use meokit::ui::Icon;

/// The key of Trash in the saved places: no file name holds a "/".
const TRASH_KEY: &str = "/trash";
/// Largest places file that is read.
const PLACES_MAX: usize = 64 * 1024;

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Kind {
    Trash,
    Folder,
    File,
}

#[derive(Clone)]
pub struct Item {
    /// The file name; "Trash" for Trash.
    pub name: String,
    /// What its place is saved under.
    pub key: String,
    /// What stands under the icon.
    pub label: String,
    pub kind: Kind,
    pub icon: Icon,
    pub size: u64,
    /// What a shortcut opens.
    pub target: Option<Target>,
}

impl PartialEq for Item {
    /// The icon follows from the kind and the name.
    fn eq(&self, o: &Item) -> bool {
        (&self.name, self.kind, self.size, &self.target) == (&o.name, o.kind, o.size, &o.target)
    }
}

/// Trash, then the folders and the files of `dir` by name. Hidden files are left out. A folder that cannot be
/// read shows Trash alone.
pub fn read(dir: &str) -> Vec<Item> {
    let trash = Item {
        name: String::from("Trash"),
        key: String::from(TRASH_KEY),
        label: String::from("Trash"),
        kind: Kind::Trash,
        icon: Icon::Bin,
        size: 0,
        target: None,
    };
    let mut out = alloc::vec![trash];
    for e in fs::read_dir(dir).unwrap_or_default() {
        if files_rules::is_hidden(&e.name) {
            continue;
        }
        let (kind, icon) = if e.is_dir { (Kind::Folder, Icon::Folder) } else { (Kind::File, crate::folder::icon_of(&e.name, false)) };
        let target = if e.is_dir { None } else { shortcuts::read(dir, &e.name) };
        // a shortcut looks like what it opens, under its name without the ending
        let (label, icon) = match &target {
            None => (e.name.clone(), icon),
            Some(t) => (String::from(shortcut::display_name(&e.name)), match t {
                Target::App(_) => Icon::App,
                Target::Path(p) if fs::metadata(p).is_ok_and(|m| m.is_dir) => crate::folder::folder_icon(p, &meokit::sandbox::home_dir()),
                Target::Path(p) => crate::folder::icon_of(fs::file_name(p), false),
            }),
        };
        out.push(Item { key: e.name.clone(), label, name: e.name, kind, icon, size: e.size, target });
    }
    out
}

/// The saved places and the file they are kept in.
#[derive(Default)]
pub struct Places {
    positions: Positions,
    /// The text on the disk, to write only what changed.
    saved: String,
}

impl Places {
    pub fn load(&mut self, file: &str) {
        if let Ok(bytes) = fs::read_limited(file, PLACES_MAX) {
            self.saved = String::from_utf8_lossy(&bytes).into_owned();
            self.positions = Positions::parse(&self.saved);
        }
    }

    fn save(&mut self, file: &str) {
        let text = self.positions.to_text();
        // a disk that cannot be written costs the places at the next start, nothing else; a link at the name leads
        // to the file that is replaced (fs::save)
        if text != self.saved && fs::save(file, text.as_bytes()).is_ok() {
            self.saved = text;
        }
    }

    /// A cell for every item there is room for. An item seen for the first time keeps the cell it gets.
    pub fn arrange(&mut self, items: &[Item], grid: &Grid, file: &str) -> Vec<(usize, Cell)> {
        let keys: Vec<&str> = items.iter().map(|i| i.key.as_str()).collect();
        let placed = self.positions.place(&keys, grid);
        self.positions.keep_only(&keys);
        for (key, cell) in keys.iter().zip(&placed) {
            if let (None, Some(c)) = (self.positions.get(key), cell) {
                self.positions.set(key, *c);
            }
        }
        self.save(file);
        placed.into_iter().enumerate().filter_map(|(i, c)| Some((i, c?))).collect()
    }

    pub fn drop_items(
        &mut self, items: &[Item], shown: &[(usize, Cell)], moved: &[usize], by: (i32, i32), grid: &Grid, file: &str,
    ) {
        let keys: Vec<&str> = shown.iter().map(|&(i, _)| items[i].key.as_str()).collect();
        let cells: Vec<Option<Cell>> = shown.iter().map(|&(_, c)| Some(c)).collect();
        self.positions.drop_items(&keys, &cells, moved, by, grid);
        self.save(file);
    }

    /// Put these items at `at`, or as near to it as cells are free (files that were dropped there).
    pub fn land(&mut self, keys: &[&str], at: Cell, grid: &Grid, file: &str) {
        self.positions.land(keys, at, grid);
        self.save(file);
    }

    pub fn rename(&mut self, from: &str, to: &str) {
        self.positions.rename(from, to);
    }

    pub fn forget(&mut self) {
        self.positions.clear();
    }
}
