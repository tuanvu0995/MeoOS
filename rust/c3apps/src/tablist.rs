//! The tabs of a window as a list with one of them shown (host test: tools/test_tablist.rs): where a new one
//! goes and which one is shown after one closes or moves. It knows nothing of what a tab holds.

use alloc::vec::Vec;

/// At least one tab, at most `MAX`.
pub struct Tabs<T> {
    items: Vec<T>,
    active: usize,
}

impl<T> Tabs<T> {
    /// As many as the toolkit's bar takes.
    pub const MAX: usize = 32;

    pub fn new(first: T) -> Tabs<T> {
        Tabs { items: alloc::vec![first], active: 0 }
    }

    pub fn len(&self) -> usize {
        self.items.len()
    }

    pub fn is_full(&self) -> bool {
        self.len() >= Self::MAX
    }

    pub fn active(&self) -> usize {
        self.active
    }

    pub fn get(&self, i: usize) -> Option<&T> {
        self.items.get(i)
    }

    /// The entry of the tab shown.
    /// Every tab's item, the active one's too.
    pub fn iter_mut(&mut self) -> impl Iterator<Item = &mut T> {
        self.items.iter_mut()
    }

    pub fn current(&mut self) -> &mut T {
        &mut self.items[self.active]
    }

    /// A new tab to the right of the shown one, which it becomes unless it opens in the background. False when
    /// there is no room.
    pub fn open(&mut self, item: T, background: bool) -> bool {
        if self.is_full() {
            return false;
        }
        self.items.insert(self.active + 1, item);
        if !background {
            self.active += 1;
        }
        true
    }

    /// Show tab `i`. False when it is shown already or not there.
    pub fn select(&mut self, i: usize) -> bool {
        if i == self.active || i >= self.len() {
            return false;
        }
        self.active = i;
        true
    }

    /// The tab after the shown one, or before it, round the ends.
    pub fn neighbour(&self, forward: bool) -> usize {
        (self.active + if forward { 1 } else { self.len() - 1 }) % self.len()
    }

    /// Close tab `i`; the last one stays. True when the tab shown is another one now: the one that took its
    /// place, or the one before when it was the last.
    pub fn close(&mut self, i: usize) -> bool {
        if self.len() < 2 || i >= self.len() {
            return false;
        }
        self.items.remove(i);
        let was_shown = i == self.active;
        if i < self.active || self.active == self.len() {
            self.active -= 1;
        }
        was_shown
    }

    /// The tab at `from` goes to the place `to`; the same tab stays shown.
    pub fn move_to(&mut self, from: usize, to: usize) {
        if from >= self.len() || to >= self.len() {
            return;
        }
        let item = self.items.remove(from);
        self.items.insert(to, item);
        self.active = if self.active == from {
            to
        } else {
            let at = self.active - usize::from(from < self.active);
            at + usize::from(to <= at)
        };
    }
}
