//! Undo and redo in Files (docs/ui/ui-guide.md, "Undo and redo"): what an action changed is noted here, and a
//! step is carried out item by item. The list of steps is `crate::undo`.
//!
//! Nothing is overwritten and nothing is deleted: an item moves only while it is still the one that was left
//! there and the place it goes to is free.

use super::*;
use crate::copyjob::Disk;
use crate::diskfs::RealDisk;
use crate::trash::{Item, KernelFs, Trash};
use crate::transfers::Finished;
use crate::undo::{Change, History, Ident, Place, Step, Way};

#[derive(Default)]
pub(super) struct Undo {
    pub history: History,
    /// The step whose items are still being moved to another drive.
    pending: Option<Pending>,
}

struct Pending {
    way: Way,
    done: Step,
    moving: Step,
    /// Jobs that have not reported.
    jobs: usize,
}

fn drive(path: &str) -> u32 {
    RealDisk::default().drive(path)
}

/// What is at `path` now; a link is itself, not what it leads to.
pub(super) fn ident(path: &str) -> Option<Ident> {
    let m = fs::metadata(path).ok()?;
    Some(Ident { drive: drive(path), number: fs::number(path), is_dir: m.is_dir, is_link: m.is_link, size: m.size })
}

/// The change that put an item from `before` at `path`.
fn at(before: Place, path: &str) -> Option<Change> {
    Some(Change { before, after: Place::Path(String::from(path)), ident: ident(path)? })
}

/// The trashed item that was at `path` and is `was`.
fn trashed(trash: &Trash<KernelFs>, list: &[Item], path: &str, was: &Ident) -> Option<Place> {
    let item = list.iter().filter(|i| i.original.as_deref() == Some(path)).find(|i| {
        trash.stored_path(i).ok().and_then(|p| ident(&p)).is_some_and(|now| was.same(&now))
    })?;
    Some(Place::Trash { volume: item.volume.clone(), stored: item.stored.clone() })
}

impl State {
    fn trash_of_user(&self) -> Trash<KernelFs> {
        Trash::new(KernelFs, &self.folder.home, sys::uid())
    }

    /// Something was made: a new folder or file.
    pub(super) fn note_made(&mut self, path: &str) {
        self.undo.history.record(at(Place::Gone, path).into_iter().collect());
    }

    pub(super) fn note_renamed(&mut self, old: &str, new: &str) {
        self.undo.history.record(at(Place::Path(String::from(old)), new).into_iter().collect());
    }

    /// Before items go to the Trash: what they are.
    pub(super) fn idents(paths: &[String]) -> Vec<(String, Ident)> {
        paths.iter().filter_map(|p| Some((p.clone(), ident(p)?))).collect()
    }

    /// After: those that are in the Trash now.
    pub(super) fn note_trashed(&mut self, before: Vec<(String, Ident)>) {
        let trash = self.trash_of_user();
        let list = trash.list();
        let step = before.into_iter().filter(|b| !fs::exists(&b.0)).filter_map(|(path, ident)| {
            let after = trashed(&trash, &list, &path, &ident)?;
            Some(Change { before: Place::Path(path), after, ident })
        });
        self.undo.history.record(step.collect());
    }

    /// Items came back from the Trash: (the item, the path it has now).
    pub(super) fn note_restored(&mut self, items: Vec<(Item, String)>) {
        let step = items.into_iter().filter_map(|(item, path)| at(Place::Trash { volume: item.volume, stored: item.stored }, &path));
        self.undo.history.record(step.collect());
    }

    /// A paste, a drop or a duplicate has ended.
    pub(super) fn note_pasted(&mut self, done: &Finished) {
        let moved = done.moved;
        // a move that left something behind cannot be taken back as one
        let step = done.made.iter().filter(|(from, _)| !moved || !fs::exists(from)).filter_map(|(from, to)| {
            at(if moved { Place::Path(from.clone()) } else { Place::Gone }, to)
        });
        self.undo.history.record(step.collect());
    }

    /// Undo or redo one step.
    pub(super) fn step_history(&mut self, way: Way) {
        let Some(mut step) = self.undo.history.take(way) else { return };
        if way == Way::Undo {
            step.reverse();
        }
        let (mut done, mut moving) = (Vec::new(), Vec::new());
        let mut failed = Vec::new();
        for mut change in step {
            match self.carry_out(way, &mut change) {
                Ok(true) => done.push(change),
                Ok(false) => moving.push(change),
                Err(why) => failed.push(why),
            }
        }
        // between drives: the copy job, one for each drive that something goes to
        let mut drives: Vec<(u32, Vec<(String, String)>)> = Vec::new();
        for change in &moving {
            let (Place::Path(from), Place::Path(to)) = change.ends(way) else { continue };
            let pair = (from.clone(), to.clone());
            let d = drive(to);
            match drives.iter_mut().find(|e| e.0 == d) {
                Some(e) => e.1.push(pair),
                None => drives.push((d, alloc::vec![pair])),
            }
        }
        let mut jobs = 0;
        for (_, pairs) in drives {
            match self.transfers.relocate(&pairs) {
                Ok(()) => jobs += 1,
                Err(why) => failed.push(why),
            }
        }
        self.show_step(way, &done);
        if let Some(first) = failed.first() {
            let verb = if way == Way::Undo { "undo" } else { "redo" };
            self.folder.fail(match failed.len() {
                1 => format!("Cannot {}: {}", verb, first),
                n => format!("Cannot {} {} items, the first: {}", verb, n, first),
            });
        }
        if jobs == 0 {
            self.finish_step(way, done);
        } else {
            self.undo.pending = Some(Pending { way, done, moving, jobs });
        }
    }

    fn finish_step(&mut self, way: Way, mut done: Step) {
        // back in the order the action had
        if way == Way::Undo {
            done.reverse();
        }
        self.undo.history.give(way, done);
    }

    /// A job of [`step_history`](State::step_history) has ended or stopped.
    pub(super) fn note_relocated(&mut self) {
        let Some(mut p) = self.undo.pending.take() else { return };
        p.jobs = p.jobs.saturating_sub(1);
        if p.jobs > 0 {
            self.undo.pending = Some(p);
            return;
        }
        let way = p.way;
        for mut change in core::mem::take(&mut p.moving) {
            let (Place::Path(from), Place::Path(to)) = change.ends(way) else { continue };
            let (from, to) = (from.clone(), to.clone());
            if let Some(now) = ident(&to).filter(|_| !fs::exists(&from)) {
                change.arrived(way, Place::Path(to), now);
                p.done.push(change);
            }
        }
        self.finish_step(way, p.done);
    }

    /// Move one item. True: done; false: it goes to another drive, which takes a job.
    fn carry_out(&mut self, way: Way, change: &mut Change) -> Result<bool, String> {
        let (from, to) = change.ends(way);
        let (from, to) = (from.clone(), to.clone());
        let trash = self.trash_of_user();
        match from {
            Place::Path(from) => {
                let name = rules::drawn(fs::file_name(&from));
                let now = ident(&from).ok_or_else(|| format!("{} is no longer there", name))?;
                if !change.ident.same(&now) {
                    return Err(format!("{} has changed", name));
                }
                let Place::Path(to) = to else {
                    if trash_rules::holds(&from, &self.folder.dir) {
                        return Err(format!("{} contains the folder that is open", name));
                    }
                    trash.trash(&from).map_err(|e| format!("{} cannot go to the Trash: {}", name, trashview::reason(e)))?;
                    crate::pins::removed(&from);
                    let place = trashed(&trash, &trash.list(), &from, &now).ok_or_else(|| format!("{} is not in the Trash", name))?;
                    change.arrived(way, place, now);
                    return Ok(true);
                };
                self.check_free(&to)?;
                if drive(&from) != drive(&to) {
                    return Ok(false);
                }
                RealDisk::default().rename(&from, &to)?;
                crate::pins::renamed(&from, &to);
                change.arrived(way, Place::Path(to), now);
                Ok(true)
            }
            Place::Trash { volume, stored } => {
                let Place::Path(to) = to else { return Err(String::from("there is nowhere to put it back")) };
                let name = rules::drawn(fs::file_name(&to));
                let list = trash.list();
                let item = list.iter().find(|i| i.volume == volume && i.stored == stored).ok_or_else(|| format!("{} is no longer in the Trash", name))?;
                let kept = trash.stored_path(item).ok().and_then(|p| ident(&p));
                if !kept.is_some_and(|now| change.ident.same(&now)) {
                    return Err(format!("{} has changed", name));
                }
                self.check_free(&to)?;
                // the Trash puts an item where it was deleted from: it must be free there too, or it would
                // get another name
                if let Some(original) = item.original.as_deref() {
                    self.check_free(original)?;
                }
                let back = trash.restore(item).map_err(|_| format!("{} cannot be restored", name))?;
                if back != to {
                    RealDisk::default().rename(&back, &to)?;
                }
                let now = ident(&to).ok_or_else(|| format!("{} is not there", name))?;
                change.arrived(way, Place::Path(to), now);
                Ok(true)
            }
            Place::Gone => Err(String::from("there is nothing to bring back")),
        }
    }

    fn check_free(&self, path: &str) -> Result<(), String> {
        // a link that leads nowhere takes the name too
        match fs::metadata(path) {
            Ok(_) => Err(format!("{} is already there", rules::drawn(fs::file_name(path)))),
            Err(_) => Ok(()),
        }
    }

    /// Read what is shown again and select what arrived in it.
    fn show_step(&mut self, way: Way, done: &[Change]) {
        if self.folder.in_place() {
            self.trash.load(&self.folder.home, &self.folder.filter, self.folder.show_extensions);
            return;
        }
        for c in done {
            if let (Place::Path(from), Place::Path(to)) = c.ends(way) {
                self.folder.moved(from, to);
            }
        }
        let arrived: Vec<&String> = done.iter().filter_map(|c| match c.ends(way.other()).0 {
            Place::Path(p) => Some(p),
            _ => None,
        }).collect();
        for p in &arrived {
            self.folder.found_also(p);
        }
        self.folder.reload();
        let searching = self.folder.searching();
        let names: Vec<String> = arrived
            .into_iter()
            .filter(|p| searching || fs::parent(p) == self.folder.dir)
            .filter_map(|p| rules::below(&self.folder.dir, p).map(String::from))
            .collect();
        self.folder.select_names(&names);
        self.folder.focus_table = true;
    }
}
