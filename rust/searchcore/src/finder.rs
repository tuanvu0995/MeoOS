//! Every file and folder below one folder whose name matches, handed out while the walk goes on: the search
//! box of Files (docs/ui/search.md, "Search in Files").

use crate::index::{Folders, Index, Limits};
use crate::matching::Query;
use alloc::string::String;

/// A walk that reports matches. Dropping it stops it.
pub struct Finder {
    index: Index,
    query: Query,
    /// The next entry of the index to look at.
    checked: usize,
    /// Matches that may still be given.
    left: usize,
    over_max: bool,
    buffer: String,
}

impl Finder {
    /// Looks below `root` and gives at most `max` matches. The entries of `root` itself are not reported: the
    /// caller lists that folder.
    pub fn new(root: &str, query: Query, limits: Limits, max: usize) -> Finder {
        Finder {
            index: Index::new(root, limits),
            query,
            checked: 0,
            left: max,
            over_max: false,
            buffer: String::new(),
        }
    }

    /// Lists one more folder and calls `found(path)` for each new match, level by level. False once there is
    /// nothing more to do.
    pub fn step(&mut self, source: &mut dyn Folders, found: &mut dyn FnMut(&str)) -> bool {
        if self.over_max {
            return false;
        }
        let scanning = self.index.step(source, 1);
        let mut path = String::new();
        while self.checked < self.index.len() {
            let i = self.checked;
            self.checked += 1;
            if self.index.depth(i) == 1 || !self.query.matches(self.index.name(i), &mut self.buffer) {
                continue;
            }
            if self.left == 0 {
                self.over_max = true;
                return false;
            }
            self.left -= 1;
            path.clear();
            self.index.path_into(i, &mut path);
            found(&path);
        }
        scanning
    }

    /// True when not every match was given: there were more than `max`, or the walk reached its limits.
    pub fn more(&self) -> bool {
        self.over_max || self.index.truncated()
    }
}
