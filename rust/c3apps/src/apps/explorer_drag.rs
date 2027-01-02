//! Dragging files in Files and the pinned folders of its sidebar (docs/ui/ui-guide.md, "Files and Editor"). The list, the
//! icons and the sidebar are sources and targets of the toolkit's drag and drop; what a drop does is decided
//! here by `crate::drag_rules` and done by the same code as paste and "Move to Trash".

use super::*;
use crate::copyjob::Disk;
use crate::diskfs::RealDisk;
use crate::drag_rules::{self as drop, Verdict};
use crate::drives_rules as rules;
use crate::folder::Sidebar;
use crate::pins;
use meokit::ui::{DragKind, DragOp, DragOver, DragWord, DropKinds, Lit};

/// The drop targets: the sidebar, the Trash view, and the items (plus how often the folder was read, so that
/// another folder's items are other targets).
pub(super) const SIDE: u32 = 1;
const TRASH_VIEW: u32 = 2;
pub(super) const TABS: u32 = 3;
const ITEMS: u32 = 0x100;
/// How long the pointer stays on a folder before it opens.
pub(super) const OPEN_MS: u32 = 800;
/// Height of the space under the last row of Places, and under the pins, that pins.
const BETWEEN_H: i32 = 20;

#[derive(Default)]
pub(super) struct Drag {
    /// The paths of our own drag of files: drawn faded while it runs.
    pub dragged: Vec<String>,
    /// The pinned folder whose row is being dragged.
    pub pin: Option<String>,
    /// Whether all items of the drag with this serial are folders.
    folders: Option<(u32, bool)>,
}

fn all_folders(paths: &[String]) -> bool {
    !paths.is_empty() && paths.iter().all(|p| drop::acceptable(p) && fs::stat(p).is_ok_and(|s| s.1))
}

/// What dropping `paths` into the folder `into` does now.
pub(super) fn judge(drives: &[rules::Drive], paths: &[String], into: &str, over: &DragOver) -> Verdict {
    // nothing is written to a read-only drive, and a drive that was pulled takes nothing
    if rules::read_only(drives, into) || !fs::stat(into).is_ok_and(|s| s.1) {
        return Verdict::Refused;
    }
    let mut disk = RealDisk::default();
    let held = drop::Held { copy: over.mods & MOD_CTRL != 0, shift: over.mods & MOD_SHIFT != 0, can_move: over.can_move, can_copy: over.can_copy };
    let verdict = drop::judge(paths, into, |p| disk.drive(p), held);
    // from a read-only drive things are copied, never taken
    if verdict == Verdict::Move && paths.iter().any(|p| rules::read_only(drives, p)) {
        return if over.can_copy { Verdict::Copy } else { Verdict::Refused };
    }
    verdict
}

pub(super) fn answer(v: Verdict) -> (DragOp, DragWord) {
    match v {
        Verdict::Move => (DragOp::Move, DragWord::Move),
        Verdict::Copy => (DragOp::Copy, DragWord::Copy),
        Verdict::Refused => (DragOp::None, DragWord::None),
    }
}

impl State {
    pub(super) fn items_zone(&self) -> u32 {
        ITEMS.wrapping_add(self.folder.read)
    }

    /// Before the list or the icons are drawn: they are a source and a target.
    pub(super) fn declare_items(&mut self, ui: &mut Ui) {
        if !matches!(self.modal, Modal::Rename(_)) {
            ui.drag_source();
            ui.drop_rows(self.items_zone(), DropKinds::Files);
        }
    }

    /// After them: start a drag, and answer one that is over the items.
    pub(super) fn follow_items(&mut self, ui: &mut Ui) {
        let zone = self.items_zone();
        if let Some(i) = ui.drag_started() {
            self.start_drag(ui, i);
        }
        let Some(over) = ui.drop_over(zone) else { return };
        let folder = over.item.filter(|&i| self.folder.entries.get(i).is_some_and(|e| e.is_dir));
        if folder.is_none() && self.folder.searching() {
            // results are of many folders: the empty space is none of them
            return ui.drop_answer(zone, Lit::Nothing, DragOp::None, DragWord::None);
        }
        let into = match folder {
            Some(i) => fs::join(&self.folder.dir, &self.folder.entries[i].name),
            None => self.folder.dir.clone(),
        };
        let lit = folder.map_or(Lit::Zone, Lit::Item);
        self.target(ui, zone, &over, &into, lit, folder.is_some());
    }

    fn start_drag(&mut self, ui: &mut Ui, pressed: usize) {
        let paths: Vec<String> = self.folder.selected_entries().into_iter().map(|e| fs::join(&self.folder.dir, &e.name)).collect();
        if ui.start_drag(&paths, self.folder.icon_of(pressed)) {
            self.drag.dragged = paths;
            self.drag.pin = None;
        }
    }

    /// A folder as a target: answer, open it when the pointer stays, and take a drop.
    fn target(&mut self, ui: &mut Ui, zone: u32, over: &DragOver, into: &str, lit: Lit, opens: bool) {
        let paths: Vec<String> = ui.drag_paths().map(|p| p.to_vec()).unwrap_or_default();
        let v = judge(&self.drives.list, &paths, into, over);
        let (op, word) = answer(v);
        ui.drop_answer(zone, lit, op, word);
        // a dragged folder is not opened: it can't go into itself
        if opens && ui.drag_held(OPEN_MS) && !paths.iter().any(|p| drop::within(into, p)) {
            self.folder.navigate(into);
            ui.request_frame();
        }
        if let Some(dropped) = ui.dropped(zone) {
            let over = dropped.over;
            let items = dropped.take();
            let paths: Vec<String> = items.iter().filter_map(|i| i.path()).map(String::from).collect();
            let v = judge(&self.drives.list, &paths, into, &over);
            if v != Verdict::Refused {
                if let Err(m) = self.transfers.paste(&paths, into, v == Verdict::Move) {
                    self.folder.fail(m);
                }
            }
        }
    }

    /// Move what was dropped on the Trash there.
    pub(super) fn trash_drop(&mut self, ui: &mut Ui, zone: u32) {
        let paths = ui.drag_paths().map(|p| p.to_vec()).unwrap_or_default();
        let good = !paths.is_empty() && paths.iter().all(|p| drop::acceptable(p));
        let lit = if zone == SIDE || zone == TABS { ui.drop_over(zone).and_then(|o| o.item).map_or(Lit::Nothing, Lit::Item) } else { Lit::Zone };
        ui.drop_answer(zone, lit, if good { DragOp::Move } else { DragOp::None }, DragWord::Move);
        if let Some(dropped) = ui.dropped(zone) {
            let paths: Vec<String> = dropped.take().iter().filter_map(|i| i.path()).filter(|p| drop::acceptable(p)).map(String::from).collect();
            self.trash_paths(&paths);
        }
    }

    /// "Move to Trash" for the menu, the key and a drop. A pinned folder that goes loses its row.
    pub(super) fn trash_paths(&mut self, paths: &[String]) {
        let before = Self::idents(paths);
        let moved = trashview::move_to_trash(paths, &self.folder.dir);
        self.note_trashed(before);
        for p in paths.iter().filter(|p| !fs::exists(p)) {
            pins::removed(p);
        }
        if self.folder.in_place() {
            self.trash.load(&self.folder.home, &self.folder.filter, self.folder.show_extensions);
        } else {
            self.folder.reload();
        }
        (self.folder.status, self.folder.status_err) = moved.status;
        if let Some((paths, title, message)) = moved.offer {
            self.modal = Modal::ConfirmDelete(paths, title, message);
        }
    }

    /// The Trash view takes files anywhere.
    pub(super) fn follow_trash_view(&mut self, ui: &mut Ui) {
        ui.drop_rect(TRASH_VIEW, DropKinds::Files, ui.last_rect());
        if ui.drop_over(TRASH_VIEW).is_some() {
            self.trash_drop(ui, TRASH_VIEW);
        }
    }

    /// After the sidebar: the drag of a pinned row, and what is dragged over the sidebar.
    pub(super) fn follow_sidebar(&mut self, ui: &mut Ui, side: &Sidebar, started: Option<usize>) {
        if let Some(path) = started.filter(|i| side.pins.contains(i)).map(|i| side.targets[i].clone()) {
            if ui.start_private_drag(path.as_bytes(), &path, crate::folder::folder_icon(&path, &self.folder.home)) {
                self.drag.pin = Some(path);
                self.drag.dragged.clear();
            }
        }
        let Some(over) = ui.drop_over(SIDE) else { return };
        match over.kind {
            DragKind::Private => self.reorder_pin(ui, side, &over),
            DragKind::Files => self.files_on_sidebar(ui, side, &over),
        }
    }

    /// The top of the pinned group, and the bottom of its row `k` counted from the first pin.
    fn pin_line(ui: &Ui, side: &Sidebar, at: usize) -> Option<i32> {
        match at {
            0 => ui.drop_row(SIDE, side.pins.start).map(|r| r.y),
            _ => ui.drop_row(SIDE, side.pins.start + at - 1).map(|r| r.y + r.h),
        }
    }

    /// A pinned row moves to another place in the group, or leaves it when dragged out of the sidebar.
    fn reorder_pin(&mut self, ui: &mut Ui, side: &Sidebar, over: &DragOver) {
        let Some(path) = self.drag.pin.clone() else { return };
        let inside = over.x >= over.rect.x && over.x < over.rect.x + over.rect.w && over.y >= over.rect.y && over.y < over.rect.y + over.rect.h;
        let at = side.pins.clone().filter(|&i| ui.drop_row(SIDE, i).is_some_and(|r| r.y + r.h / 2 < over.y)).count();
        match Self::pin_line(ui, side, at) {
            Some(y) if inside => ui.drop_answer(SIDE, Lit::Line(y), DragOp::Move, DragWord::Move),
            _ => ui.drop_answer(SIDE, Lit::Nothing, DragOp::Move, DragWord::Unpin),
        }
        if ui.dropped(SIDE).is_some() {
            let mut list = pins::load();
            if inside {
                drop::pin(&mut list, &path, at);
            } else {
                list.retain(|p| *p != path);
            }
            self.save_pins(&list);
        }
    }

    /// Where folders dragged to this place would be pinned, as (position among the pins, height of the line).
    fn pin_place(ui: &Ui, side: &Sidebar, over: &DragOver) -> Option<(usize, i32)> {
        let count = side.pins.len();
        if let Some(i) = over.item.filter(|i| side.pins.contains(i)) {
            let after = drop::between(over.y - over.item_rect.y, over.item_rect.h)?;
            let at = i - side.pins.start + after as usize;
            return Some((at, Self::pin_line(ui, side, at)?));
        }
        if over.item.is_some() {
            return None; // on a built-in row the whole row is its folder
        }
        let places = ui.drop_row(SIDE, side.last_place).map(|r| r.y + r.h)?;
        if count == 0 {
            return (over.y >= places && over.y < places + BETWEEN_H).then_some((0, places));
        }
        let (top, bottom) = (Self::pin_line(ui, side, 0)?, Self::pin_line(ui, side, count)?);
        if over.y >= places && over.y < top {
            Some((0, top))
        } else if over.y >= bottom && over.y < bottom + BETWEEN_H {
            Some((count, bottom))
        } else {
            None
        }
    }

    fn files_on_sidebar(&mut self, ui: &mut Ui, side: &Sidebar, over: &DragOver) {
        if self.drag.folders.map(|f| f.0) != Some(over.serial) {
            let folders = ui.drag_paths().is_some_and(all_folders);
            self.drag.folders = Some((over.serial, folders));
        }
        let folders = self.drag.folders.is_some_and(|f| f.1);
        if let Some((at, y)) = Self::pin_place(ui, side, over).filter(|_| folders) {
            let op = if over.can_copy { DragOp::Copy } else { DragOp::Move };
            ui.drop_answer(SIDE, Lit::Line(y), op, DragWord::Pin);
            if let Some(dropped) = ui.dropped(SIDE) {
                let paths: Vec<String> = dropped.take().iter().filter_map(|i| i.path()).map(String::from).collect();
                if all_folders(&paths) {
                    let mut list = pins::load();
                    let full = paths.iter().enumerate().filter(|(k, p)| !drop::pin(&mut list, p, at + k)).count() > 0;
                    self.save_pins(&list);
                    if full {
                        self.folder.fail(format!("No more than {} folders can be pinned", drop::PIN_MAX));
                    }
                }
            }
            return;
        }
        let Some(i) = over.item.filter(|&i| !side.missing[i]) else { return };
        let target = side.targets[i].clone();
        if target.is_empty() {
            return; // a heading, or a drive that is not mounted
        }
        if target == trashview::PLACE {
            self.trash_drop(ui, SIDE);
        } else {
            self.target(ui, SIDE, over, &target, Lit::Item(i), true);
        }
    }

    pub(super) fn save_pins(&mut self, list: &[String]) {
        if !pins::store(list) {
            self.folder.fail(String::from("The pinned folders could not be saved"));
        }
        self.pins_read = None;
    }

    /// "Pin to sidebar" and "Unpin".
    pub(super) fn toggle_pin(&mut self, path: &str) {
        let mut list = pins::load();
        if list.iter().any(|p| p == path) {
            list.retain(|p| p != path);
        } else if !drop::pin(&mut list, path, usize::MAX) {
            return self.folder.fail(format!("No more than {} folders can be pinned", drop::PIN_MAX));
        }
        self.save_pins(&list);
    }

    /// The pinned folders and whether each is there: read again when another window changed them, when the
    /// view went elsewhere and when the window got the focus.
    pub(super) fn read_pins(&mut self, got_focus: bool) {
        let key = (settings::get_int(pins::KEY_PINS, 0), self.folder.read);
        if got_focus || self.pins_read != Some(key) {
            self.pins_read = Some(key);
            self.pins = pins::load().into_iter().map(|p| (p.clone(), fs::stat(&p).is_ok_and(|s| s.1))).collect();
        }
    }

    /// The page shown after a click on a pinned folder that is not there.
    pub(super) fn missing_page(&mut self, ui: &mut Ui, path: &str, unpin: bool) {
        let (w, h) = (ui.width_available(), ui.height_available());
        let r = ui.place(w, h);
        let line = theme::CTRL_H;
        let top = r.y + (r.h - 3 * line) / 2;
        let centred = |ui: &mut Ui, font: Font, text: &str, y: i32, color| {
            let text = meokit::ui::fit_text(font, text, r.w);
            let x = r.x + (r.w - text_width(font, &text)) / 2;
            ui.canvas().text(font, x, y, &text, color);
        };
        centred(ui, Font::Bold, "Folder not found", top, theme::fg());
        centred(ui, Font::Body, path, top + font_height(Font::Body), theme::text2());
        let button = ui.button_width("Unpin");
        if unpin && ui.button_at(r.x + (r.w - button) / 2, top + 2 * line + theme::ROW_GAP * 2, "Unpin") {
            self.toggle_pin(path);
            self.missing = None;
            ui.request_frame();
        }
    }
}
