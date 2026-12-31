//! Where the user put the icons: a cell per file name, kept in a small text file. A stored cell that does not
//! fit today (smaller screen, larger icons) is kept, so the icon returns to it when it fits again.

use super::grid::{Cell, Grid};
use alloc::collections::{BTreeMap, BTreeSet};
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use core::fmt::Write;

/// First line of the file; the number is the version of the format.
const MAGIC: &str = "positions 1";
/// Largest column or row that is stored.
const CELL_MAX: i32 = 999;
/// Most positions kept. The desktop of a large screen has room for fewer icons.
pub const ENTRIES_MAX: usize = 1000;

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Positions {
    cells: BTreeMap<String, Cell>,
}

impl Positions {
    /// Read the file. Lines that make no sense are skipped: a damaged file costs positions, never files.
    pub fn parse(text: &str) -> Self {
        let mut out = Positions::default();
        let mut lines = text.lines();
        if lines.next() != Some(MAGIC) {
            return out;
        }
        for line in lines {
            let mut part = line.splitn(3, ' ');
            let mut number = || part.next()?.parse::<i32>().ok().filter(|n| (0..=CELL_MAX).contains(n));
            if let (Some(col), Some(row)) = (number(), number()) {
                if let Some(name) = part.next() {
                    out.set(name, Cell { col, row });
                }
            }
        }
        out
    }

    /// The content of the file: `<column> <row> <file name>` per line.
    pub fn to_text(&self) -> String {
        let mut s = String::from(MAGIC);
        s.push('\n');
        for (name, c) in &self.cells {
            let _ = writeln!(s, "{} {} {}", c.col, c.row, name);
        }
        s
    }

    /// Remember a cell. A name that cannot be stored on one line, or one too many, is not remembered.
    pub fn set(&mut self, name: &str, cell: Cell) {
        let known = self.cells.contains_key(name);
        if !name.is_empty() && !name.contains(['\n', '\r']) && (known || self.cells.len() < ENTRIES_MAX) {
            self.cells.insert(name.to_string(), cell);
        }
    }

    pub fn get(&self, name: &str) -> Option<Cell> {
        self.cells.get(name).copied()
    }

    /// A file was renamed: its icon stays where it is.
    pub fn rename(&mut self, from: &str, to: &str) {
        if let Some(c) = self.cells.remove(from) {
            self.set(to, c);
        }
    }

    /// Forget every position: the next `place` puts the items in the order given ("Sort by").
    pub fn clear(&mut self) {
        self.cells.clear();
    }

    /// Forget the files that are gone.
    pub fn keep_only(&mut self, names: &[&str]) {
        let names: BTreeSet<&str> = names.iter().copied().collect();
        self.cells.retain(|n, _| names.contains(n.as_str()));
    }

    /// A cell for every item, in the order of `names`. Stored cells win, the first of two items on one cell
    /// keeps it, and the others take the first free cells. `None`: the desktop is full. The stored positions
    /// do not change.
    pub fn place(&self, names: &[&str], grid: &Grid) -> Vec<Option<Cell>> {
        let mut used = BTreeSet::new();
        let mut out: Vec<Option<Cell>> =
            names.iter().map(|n| self.get(n).filter(|&c| grid.contains(c) && used.insert(c))).collect();
        let mut free = grid.cells().filter(|c| !used.contains(c));
        for slot in out.iter_mut().filter(|s| s.is_none()) {
            *slot = free.next();
        }
        out
    }

    /// Files dropped at a cell: each takes the nearest cell to `at` that no other name holds.
    pub fn land(&mut self, names: &[&str], at: Cell, grid: &Grid) {
        let others = self.cells.iter().filter(|(n, _)| !names.contains(&n.as_str()));
        let mut used: BTreeSet<Cell> = others.map(|(_, c)| *c).collect();
        let distance = |c: &Cell| ((c.col - at.col).abs() + (c.row - at.row).abs(), *c);
        for name in names {
            if let Some(to) = grid.cells().filter(|c| !used.contains(c)).min_by_key(distance) {
                used.insert(to);
                self.set(name, to);
            }
        }
    }

    /// Drop dragged items: `placed` is what `place` returned, `moved` the indexes of the dragged items, and
    /// each moves by the same number of cells. An item whose cell is taken or outside goes to the nearest free
    /// one. Every visible item is stored, so that nothing else moves afterwards.
    pub fn drop_items(
        &mut self, names: &[&str], placed: &[Option<Cell>], moved: &[usize], by: (i32, i32), grid: &Grid,
    ) {
        let mut used: BTreeSet<Cell> =
            placed.iter().enumerate().filter(|(i, _)| !moved.contains(i)).filter_map(|(_, c)| *c).collect();
        for (i, c) in placed.iter().enumerate() {
            if let (false, Some(c)) = (moved.contains(&i), c) {
                self.set(names[i], *c);
            }
        }
        for &i in moved {
            let Some(c) = placed.get(i).copied().flatten() else { continue };
            let want = Cell { col: c.col + by.0, row: c.row + by.1 };
            let distance = |c: &Cell| ((c.col - want.col).abs() + (c.row - want.row).abs(), *c);
            if let Some(to) = grid.cells().filter(|c| !used.contains(c)).min_by_key(distance) {
                used.insert(to);
                self.set(names[i], to);
            }
        }
    }
}
