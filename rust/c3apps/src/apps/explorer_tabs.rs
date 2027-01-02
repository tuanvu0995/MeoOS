//! Files: tabs in the title bar (docs/ui/ui-guide.md, "Files"). The tab shown is the window as it is (`State`);
//! each other one keeps only where it stood (`folder::Place`): no list of files, no thumbnails and no search,
//! and its folder is read again when it is shown. The clipboard, undo and the pastes are the window's.

use super::*;
use super::drag::{self, answer, judge};
use crate::drag_rules::{self as drop, Verdict};
use crate::folder::Place;
use crate::tablist::Tabs;
use meokit::ui::{DropKinds, Lit, Tab as Label, TabPicture, TabsEvent, TitleTabs};

/// What a tab keeps while another one is shown.
pub(super) struct Kept {
    pub(super) place: Place,
    /// The selection of a tab that shows the Trash.
    pub(super) trash: Vec<(String, String)>,
    /// From before its search (`Search::before`).
    pub(super) before: Option<(Vec<String>, i32)>,
}

pub(super) struct Strip {
    pub(super) tabs: Tabs<Option<Kept>>,
    widget: TitleTabs,
}

impl Default for Strip {
    fn default() -> Strip {
        Strip { tabs: Tabs::new(None), widget: TitleTabs::default() }
    }
}

impl State {
    /// Was the folder of tab `i` on a drive that is gone?
    fn tab_gone(&self, i: usize) -> bool {
        match self.strip.tabs.get(i) {
            Some(Some(kept)) if i != self.strip.tabs.active() => kept.place.gone,
            _ => self.folder.gone,
        }
    }

    /// The folder of tab `i`, or the Trash's place.
    fn tab_dir(&self, i: usize) -> &str {
        match self.strip.tabs.get(i) {
            Some(Some(kept)) if i != self.strip.tabs.active() => &kept.place.dir,
            _ => &self.folder.dir,
        }
    }

    /// In every frame, first: the strip in the title bar, what is done in it and what is dragged over it.
    pub(super) fn follow_tabs(&mut self, ui: &mut Ui) {
        let count = self.strip.tabs.len();
        if count < 2 {
            return ui.no_title_tabs(&mut self.strip.widget);
        }
        let active = self.strip.tabs.active();
        let named: Vec<(String, &str)> = (0..count)
            .map(|i| match self.tab_dir(i) {
                trashview::PLACE => (String::from(trashview::TITLE), "bin"),
                dir => (rules::drawn(rules::tab_title(dir, &self.folder.home)), if dir == "/" { "gear" } else { "files" }),
            })
            .collect();
        let labels: Vec<Label> = named.iter().map(|(title, icon)| Label { picture: TabPicture::Icon(icon), ..Label::new(title) }).collect();
        ui.drop_rows(drag::TABS, DropKinds::Files);
        match ui.title_tabs(&mut self.strip.widget, &labels, active) {
            TabsEvent::Select(i) => self.show_tab(ui, i),
            TabsEvent::Close(i) => self.close_tab(ui, i),
            TabsEvent::New => self.new_tab(ui),
            TabsEvent::Move { from, to } => {
                self.strip.tabs.move_to(from, to);
                ui.request_frame();
            }
            _ => {}
        }
        self.files_on_tabs(ui);
    }

    /// Files over a tab: a drop puts them into its folder; a stay shows the tab, and the drag goes on there.
    fn files_on_tabs(&mut self, ui: &mut Ui) {
        let Some(over) = ui.drop_over(drag::TABS) else { return };
        let Some(i) = over.item.filter(|&i| i < self.strip.tabs.len()) else { return };
        let into = String::from(self.tab_dir(i));
        if into == trashview::PLACE {
            self.trash_drop(ui, drag::TABS);
        } else {
            let paths: Vec<String> = ui.drag_paths().map(|p| p.to_vec()).unwrap_or_default();
            let gone = self.tab_gone(i);
            let (op, word) = answer(if gone { Verdict::Refused } else { judge(&self.drives.list, &paths, &into, &over) });
            ui.drop_answer(drag::TABS, Lit::Item(i), op, word);
            if let Some(dropped) = ui.dropped(drag::TABS) {
                let over = dropped.over;
                let paths: Vec<String> = dropped.take().iter().filter_map(|i| i.path()).map(String::from).collect();
                let v = judge(&self.drives.list, &paths, &into, &over);
                if !gone && v != Verdict::Refused {
                    if let Err(m) = self.transfers.paste(&paths, &into, v == Verdict::Move) {
                        self.folder.fail(m);
                    }
                }
                return;
            }
            // a dragged folder is not opened: it can't go into itself
            if paths.iter().any(|p| drop::within(&into, p)) {
                return;
            }
        }
        if ui.drag_held(drag::OPEN_MS) {
            self.show_tab(ui, i);
        }
    }

    /// Put away what the shown tab holds. A name being edited ends as with a click elsewhere.
    fn leave_tab(&mut self, ui: &mut Ui) {
        self.close_what_belongs_to_the_folder();
        let trash = if self.folder.in_place() { self.trash.selected_keys() } else { Vec::new() };
        let kept = Kept { place: self.folder.leave(ui.list_scroll()), trash, before: self.search.before.take() };
        *self.strip.tabs.current() = Some(kept);
    }

    pub(super) fn close_what_belongs_to_the_folder(&mut self) {
        self.modal = Modal::None;
        self.preview.close();
        self.missing = None;
        self.search.stop();
        self.search.before = None;
        self.search.restore = None;
    }

    /// Show what the now active tab keeps.
    fn enter_tab(&mut self, ui: &mut Ui) {
        ui.request_frame();
        let Some(kept) = self.strip.tabs.current().take() else { return };
        self.folder.enter(&kept.place);
        self.sync_trash();
        self.search.before = kept.before;
        if self.folder.in_place() {
            self.trash.select(&kept.trash);
        }
        if !self.folder.filter.is_empty() {
            self.search.typed_at = ui.now;
            self.search.restore = Some((kept.place.selected, kept.place.scroll));
        }
        ui.set_list_scroll(kept.place.scroll);
    }

    pub(super) fn show_tab(&mut self, ui: &mut Ui, i: usize) {
        if i == self.strip.tabs.active() || i >= self.strip.tabs.len() {
            return;
        }
        self.leave_tab(ui);
        self.strip.tabs.select(i);
        self.enter_tab(ui);
    }

    /// The next or the previous tab.
    pub(super) fn step_tab(&mut self, ui: &mut Ui, forward: bool) {
        let to = self.strip.tabs.neighbour(forward);
        self.show_tab(ui, to);
    }

    fn kept_of(&self, dir: &str) -> Kept {
        Kept { place: self.folder.new_place(dir), trash: Vec::new(), before: None }
    }

    /// A new tab of the folder shown, right of the current one.
    pub(super) fn new_tab(&mut self, ui: &mut Ui) {
        if self.strip.tabs.is_full() {
            return;
        }
        let new = self.kept_of(&self.folder.dir);
        self.leave_tab(ui);
        self.strip.tabs.open(Some(new), false);
        self.enter_tab(ui);
    }

    /// A tab of the folder `dir`, behind the current one.
    pub(super) fn open_in_tab(&mut self, ui: &mut Ui, dir: &str) {
        let new = self.kept_of(dir);
        if self.strip.tabs.open(Some(new), true) {
            ui.request_frame();
        }
    }

    pub(super) fn close_tab(&mut self, ui: &mut Ui, i: usize) {
        if self.strip.tabs.close(i) {
            self.close_what_belongs_to_the_folder();
            self.enter_tab(ui);
        }
        ui.request_frame();
    }
}
