//! Drag and drop on the desktop (docs/ui/desktop.md, "Drag and drop"): the icons are a source, and a folder's
//! icon, Trash and the empty desktop are targets. What a drop does is decided by the rules Files uses
//! (`crate::drag_rules`) and copied by the same queue as its pastes (`Desk::transfers`, `windows.rs`).

use super::actions::{self, tell};
use super::items::Kind;
use super::Desk;
use crate::copyjob::Disk;
use crate::desktop::grid::Cell;
use crate::diskfs::RealDisk;
use crate::drag_rules::{self as rules, Verdict};
use crate::transfers::Finished;
use crate::{pins, trash};
use alloc::collections::VecDeque;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs;
use meokit::ui::{DragKind, DragOp, DragOver, DragWord, DropKinds, Icon, Lit, Ui, MOD_CTRL, MOD_SHIFT};

/// The one drop target: the whole desktop. Which icon is under the pointer is looked up here.
const ZONE: u32 = 1;
/// How long a drag stays on a folder before Files opens it.
const OPEN_MS: u32 = 800;

/// The files one transfer brings onto the desktop, and the cell they were dropped on.
struct Landing {
    cell: Cell,
    /// The names that were dropped.
    dropped: Vec<String>,
    /// Those of them that are not on the desktop yet.
    waiting: Vec<String>,
}

#[derive(Default)]
pub struct Drag {
    /// Where the button went down last, in the window.
    down: (i32, i32),
    held: bool,
    /// The keys of the icons of the desktop's own drag; empty when none runs.
    own: Vec<String>,
    /// The icon (index into `shown`) under a drag that may be dropped on it.
    pub on: Option<usize>,
    /// The last judgement and what it was made for: the drag, the folder and the modifiers. Judging reads
    /// the disk, so it is not done again for every frame.
    judged: Option<(u32, String, u8, Verdict)>,
    /// One entry for each transfer into the desktop folder, in the order of the queue.
    landing: VecDeque<Landing>,
}

impl Drag {
    pub fn follow_pointer(&mut self, (x, y, held): (i32, i32, bool)) {
        if held && !self.held {
            self.down = (x, y);
        }
        self.held = held;
    }

    /// Is the item with this key being dragged from here? It is drawn faded then.
    pub fn takes(&self, key: &str) -> bool {
        self.own.iter().any(|k| k == key)
    }
}

/// Files that a transfer is bringing appear: each gets a cell at the place of the drop.
pub fn land(d: &mut Desk) {
    let grid = d.grid();
    for l in d.drag.landing.iter_mut() {
        let here: Vec<&str> =
            l.waiting.iter().map(String::as_str).filter(|n| d.items.iter().any(|i| i.name == *n)).collect();
        if here.is_empty() {
            continue;
        }
        d.places.land(&here, l.cell, &grid, &d.places_file);
        l.waiting.retain(|n| !d.items.iter().any(|i| i.name == *n));
    }
}

/// Transfers have ended: pins follow what was moved, and what got another name on the desktop (a second copy)
/// goes to the place of its drop.
pub fn finished(d: &mut Desk, done: Vec<Finished>) {
    for f in done {
        for (from, to) in f.pairs.iter().filter(|p| !fs::exists(&p.0)) {
            pins::renamed(from, to);
        }
        if f.into == d.dir {
            if let Some(mut l) = d.drag.landing.pop_front() {
                let renamed = f.names.iter().filter(|n| !l.dropped.contains(n)).cloned();
                l.waiting.extend(renamed);
                d.drag.landing.push_front(l);
                d.rescan();
                land(d);
                d.drag.landing.pop_front();
            }
        }
    }
    d.rescan();
    d.arrange();
}

/// After the grid, which is the last thing placed: start a drag of the icons, and answer one that is over
/// the desktop.
pub fn follow(d: &mut Desk, ui: &mut Ui) {
    ui.drop_rect(ZONE, DropKinds::Both, ui.last_rect());
    if let Some(i) = ui.drag_started() {
        start(d, ui, i);
    }
    let lit = match ui.drop_over(ZONE) {
        Some(over) => target(d, ui, &over),
        None => {
            d.drag.judged = None;
            None
        }
    };
    if lit != d.drag.on {
        d.drag.on = lit;
        ui.request_frame();
    }
    if !ui.drag_running() {
        d.drag.own.clear();
    }
}

fn start(d: &mut Desk, ui: &mut Ui, pressed: usize) {
    let shown = if d.sel.is_selected(pressed) { d.sel.indices() } else { alloc::vec![pressed] };
    let items = shown.iter().filter_map(|&i| d.item(i));
    let paths: Vec<String> =
        items.clone().filter(|i| i.kind != Kind::Trash).map(|i| fs::join(&d.dir, &i.name)).collect();
    let keys: Vec<String> = items.map(|i| i.key.clone()).collect();
    let icon = match d.item(pressed) {
        Some(i) if i.kind != Kind::Trash => i.icon,
        _ => d.selected().iter().find(|i| i.kind != Kind::Trash).map_or(Icon::Folder, |i| i.icon),
    };
    // Trash alone is no file: it can only be moved about on the desktop
    let started = if paths.is_empty() {
        ui.start_private_drag(b"trash", "Trash", icon)
    } else {
        ui.start_drag(&paths, icon)
    };
    if started {
        d.drag.own = keys;
    }
}

/// A drag over the desktop. Returns the icon to light.
fn target(d: &mut Desk, ui: &mut Ui, over: &DragOver) -> Option<usize> {
    let at = (over.x - over.rect.x, over.y - over.rect.y);
    let icon = d.hit(at.0, at.1).filter(|&i| d.item(i).is_some_and(|it| it.kind != Kind::File));
    let paths: Vec<String> = match over.kind {
        DragKind::Files => ui.drag_paths().map(|p| p.to_vec()).unwrap_or_default(),
        DragKind::Private => Vec::new(),
    };
    match icon.and_then(|i| d.item(i).map(|it| (i, it.kind, fs::join(&d.dir, &it.name)))) {
        Some((i, Kind::Trash, _)) => to_trash(d, ui, i, &paths),
        Some((i, _, into)) => to_folder(d, ui, over, i, &into, &paths),
        None => {
            onto_desktop(d, ui, over, at, &paths);
            None
        }
    }
}

fn to_trash(d: &mut Desk, ui: &mut Ui, i: usize, paths: &[String]) -> Option<usize> {
    let trashed = fs::join(&d.home, ".trash");
    let good = !paths.is_empty() && paths.iter().all(|p| rules::acceptable(p) && !rules::within(p, &trashed));
    ui.drop_answer(ZONE, Lit::Item(i), if good { DragOp::Move } else { DragOp::None }, DragWord::Move);
    if let Some(dropped) = ui.dropped(ZONE) {
        let mut failed = None;
        for item in dropped.take() {
            let Some(path) = item.path().filter(|p| good && rules::acceptable(p)) else { continue };
            // a drag never deletes: what Trash does not take stays where it is
            match trash::trash(path) {
                Ok(()) => pins::removed(path),
                Err(e) => failed = Some(format!("Cannot move {} to Trash: {}", item.name(), actions::why(e))),
            }
        }
        d.rescan();
        if let Some(message) = failed {
            tell(d, message);
        }
    }
    good.then_some(i)
}

/// What dropping `paths` into the folder `into` does now.
fn judge(d: &mut Desk, paths: &[String], into: &str, over: &DragOver) -> Verdict {
    let mods = over.mods & (MOD_CTRL | MOD_SHIFT);
    if let Some((serial, folder, held, v)) = &d.drag.judged {
        if (*serial, folder.as_str(), *held) == (over.serial, into, mods) {
            return *v;
        }
    }
    let mut disk = RealDisk::default();
    let same = paths.first().is_some_and(|p| disk.drive(p) == disk.drive(into));
    let v = match rules::verdict(paths, into, same, mods & MOD_CTRL != 0, mods & MOD_SHIFT != 0) {
        // a source that only allows one of the two
        Verdict::Move if !over.can_move => Verdict::Copy,
        Verdict::Copy if !over.can_copy => Verdict::Move,
        v => v,
    };
    d.drag.judged = Some((over.serial, String::from(into), mods, v));
    v
}

fn answer(v: Verdict) -> (DragOp, DragWord) {
    match v {
        Verdict::Move => (DragOp::Move, DragWord::Move),
        Verdict::Copy => (DragOp::Copy, DragWord::Copy),
        Verdict::Refused => (DragOp::None, DragWord::None),
    }
}

/// The paths of what was dropped.
fn dropped_paths(items: Vec<meokit::ui::DropItem>) -> Vec<String> {
    items.iter().filter_map(|i| i.path()).map(String::from).collect()
}

fn to_folder(
    d: &mut Desk, ui: &mut Ui, over: &DragOver, i: usize, into: &str, paths: &[String],
) -> Option<usize> {
    let v = judge(d, paths, into, over);
    let (op, word) = answer(v);
    ui.drop_answer(ZONE, Lit::Item(i), op, word);
    // a dragged folder is not opened: it can't go into itself
    if ui.drag_held(OPEN_MS) && !paths.is_empty() && !paths.iter().any(|p| rules::within(into, p)) {
        actions::start(d, "explorer", Some(into));
    }
    if let Some(dropped) = ui.dropped(ZONE) {
        let paths = dropped_paths(dropped.take());
        if v != Verdict::Refused {
            if let Err(message) = d.transfers.paste(&paths, into, v == Verdict::Move) {
                tell(d, message);
            }
        }
    }
    (v != Verdict::Refused).then_some(i)
}

/// Over no folder: icons that are on the desktop move to where they are dropped; other files come to it.
fn onto_desktop(d: &mut Desk, ui: &mut Ui, over: &DragOver, at: (i32, i32), paths: &[String]) {
    let own = !d.drag.own.is_empty();
    let here = !paths.is_empty() && paths.iter().all(|p| fs::parent(p) == d.dir);
    // with Ctrl, a second one of each is asked for
    let rearrange = over.kind == DragKind::Private || (own || here) && over.mods & MOD_CTRL == 0;
    if rearrange {
        ui.drop_answer(ZONE, Lit::Nothing, DragOp::Move, DragWord::None);
        if let Some(dropped) = ui.dropped(ZONE) {
            if own {
                let moved: Vec<usize> =
                    (0..d.shown.len()).filter(|&i| d.item(i).is_some_and(|it| d.drag.takes(&it.key))).collect();
                d.drop_icons(&moved, over.x - d.drag.down.0, over.y - d.drag.down.1);
            } else {
                let paths = dropped_paths(dropped.take());
                let names: Vec<&str> = paths.iter().map(|p| fs::file_name(p)).collect();
                let grid = d.grid();
                d.places.land(&names, grid.at(at.0, at.1), &grid, &d.places_file);
                d.arrange();
            }
        }
        return;
    }
    let dir = d.dir.clone();
    let v = judge(d, paths, &dir, over);
    let (op, word) = answer(v);
    ui.drop_answer(ZONE, Lit::Zone, op, word);
    if let Some(dropped) = ui.dropped(ZONE) {
        let paths = dropped_paths(dropped.take());
        if v == Verdict::Refused {
            return;
        }
        let cell = d.grid().at(at.0, at.1);
        match d.transfers.paste(&paths, &dir, v == Verdict::Move) {
            Err(message) => tell(d, message),
            Ok(()) => {
                let dropped: Vec<String> = paths.iter().map(|p| String::from(fs::file_name(p))).collect();
                let waiting = dropped.iter().filter(|n| !fs::exists(&fs::join(&dir, n))).cloned().collect();
                d.drag.landing.push_back(Landing { cell, dropped, waiting });
            }
        }
    }
}
