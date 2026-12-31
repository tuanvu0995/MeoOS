//! What Files can undo and redo, as data: the steps, what each one changed and in what order they come back.
//! No file system calls (host test: tools/test_undo.rs); doing a change is apps/explorer_undo.rs.

use alloc::collections::VecDeque;
use alloc::string::String;
use alloc::vec::Vec;

/// The most steps that can be undone.
pub const STEPS_MAX: usize = 20;

/// Where an item is.
#[derive(Clone, Debug, PartialEq)]
pub enum Place {
    Path(String),
    /// In the trash of `volume`, under the name `stored`.
    Trash { volume: String, stored: String },
    /// It did not exist before the step made it. Undoing moves it to the Trash, never deletes it.
    Gone,
}

/// What an item was when it was left, to see whether it is still that one.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Ident {
    pub drive: u32,
    /// The file's number, where the file system gives one.
    pub number: Option<u64>,
    pub is_dir: bool,
    pub is_link: bool,
    pub size: u64,
}

impl Ident {
    /// The same item: drive, type and number. Without numbers a file has to have the same size.
    pub fn same(&self, now: &Ident) -> bool {
        (self.drive, self.is_dir, self.is_link, self.number) == (now.drive, now.is_dir, now.is_link, now.number)
            && (self.number.is_some() || self.is_dir || self.size == now.size)
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Way {
    Undo,
    Redo,
}

impl Way {
    pub fn other(self) -> Way {
        match self {
            Way::Undo => Way::Redo,
            Way::Redo => Way::Undo,
        }
    }
}

/// One item of a step.
#[derive(Clone, Debug, PartialEq)]
pub struct Change {
    pub before: Place,
    pub after: Place,
    /// The item where it is now.
    pub ident: Ident,
}

impl Change {
    /// (where the item is, where it goes).
    pub fn ends(&self, way: Way) -> (&Place, &Place) {
        match way {
            Way::Undo => (&self.after, &self.before),
            Way::Redo => (&self.before, &self.after),
        }
    }

    /// The item has arrived, and is now what `ident` says, at `place` (in the Trash its name is only known now).
    pub fn arrived(&mut self, way: Way, place: Place, ident: Ident) {
        match way {
            Way::Undo => self.before = place,
            Way::Redo => self.after = place,
        }
        self.ident = ident;
    }
}

/// What one action of the user changed.
pub type Step = Vec<Change>;

#[derive(Default)]
pub struct History {
    done: VecDeque<Step>,
    undone: Vec<Step>,
    /// A step is being undone or redone.
    running: bool,
    /// A new action came while it ran: what is undone then cannot be redone.
    overtaken: bool,
}

impl History {
    /// A new action: it can be undone, and nothing can be redone any more.
    pub fn record(&mut self, step: Step) {
        if step.is_empty() {
            return;
        }
        self.undone.clear();
        self.overtaken = self.running;
        self.push(step);
    }

    fn push(&mut self, step: Step) {
        self.done.push_back(step);
        if self.done.len() > STEPS_MAX {
            self.done.pop_front();
        }
    }

    pub fn can(&self, way: Way) -> bool {
        !self.running
            && match way {
                Way::Undo => !self.done.is_empty(),
                Way::Redo => !self.undone.is_empty(),
            }
    }

    /// The step to undo or redo; [`give`](History::give) ends it.
    pub fn take(&mut self, way: Way) -> Option<Step> {
        if !self.can(way) {
            return None;
        }
        let step = match way {
            Way::Undo => self.done.pop_back(),
            Way::Redo => self.undone.pop(),
        };
        self.running = step.is_some();
        self.overtaken = false;
        step
    }

    /// The changes of the taken step that were carried out; those that were not are forgotten.
    pub fn give(&mut self, way: Way, step: Step) {
        self.running = false;
        if step.is_empty() {
            return;
        }
        match way {
            Way::Undo if !self.overtaken => self.undone.push(step),
            Way::Undo => {}
            Way::Redo => self.push(step),
        }
    }
}
