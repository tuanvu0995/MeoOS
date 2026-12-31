//! The menus of the window: what they list and what a choice does. Keys that work without a menu (T, D, W, M,
//! the arrows, Enter, Delete) are handled in `main.rs` and only shown here. Close and Quit are the system's.

use super::dialogs::Modal;
use super::state::Item;
use super::{App, VIEWS, VIEW_NAMES};
use calcore::date::DateTime;
use meokit::ui::{Menu, Ui};

impl App {
    /// Declares the menus. Call it first in every frame.
    pub(super) fn menus(&mut self, ui: &mut Ui) {
        let picked = self.selected().is_some();
        let view = self.state.conf.view;
        let mut shown = Menu::new("View");
        for (v, name) in VIEWS.iter().zip(VIEW_NAMES) {
            shown = shown.check(name, &name[..1], *v == view);
        }
        let shown = shown.sep().item_hint("Today", "T").item_hint("Previous", "Left").item_hint("Next", "Right");
        ui.menubar(
            "Calendar",
            &[
                Menu::new("File")
                    .item("New event", "Ctrl+N")
                    .sep()
                    .item("Import...", "Ctrl+O")
                    .item("Export...", ""),
                Menu::new("Edit")
                    .item_hint("Edit event", "Enter")
                    .enabled(picked)
                    .item("Duplicate", "Ctrl+D")
                    .enabled(picked)
                    .item_hint("Delete", "Delete")
                    .enabled(picked)
                    .sep()
                    .item("Copy", "Ctrl+C")
                    .enabled(picked)
                    .item("Paste", "Ctrl+V")
                    .enabled(self.clipboard.is_some()),
                shown,
            ],
        );
    }

    /// The selected event, while it still exists.
    fn selected(&self) -> Option<Item> {
        self.state.selected.filter(|i| self.state.event(i).is_some())
    }

    /// Does what was chosen from a menu or by its shortcut. Not called while a dialog is open.
    pub(super) fn menu_choices(&mut self, ui: &mut Ui) {
        if ui.menu_item("File/New event") {
            self.new_event();
        } else if ui.menu_item("File/Import...") {
            self.modal = Modal::PickImport(None);
        } else if ui.menu_item("File/Export...") {
            self.modal = Modal::ExportFrom { calendar: 0 };
        } else if ui.menu_item("Edit/Paste") {
            self.paste(DateTime::midnight(self.state.day).to_secs(), false);
        } else if ui.menu_item("View/Today") {
            self.state.go_today();
        } else if ui.menu_item("View/Previous") {
            self.state.step(-1);
        } else if ui.menu_item("View/Next") {
            self.state.step(1);
        } else if let Some(v) = VIEWS.iter().zip(VIEW_NAMES).find(|(_, n)| ui.menu_item(&alloc::format!("View/{n}"))) {
            self.show_view(*v.0);
        } else if let Some(item) = self.selected() {
            if ui.menu_item("Edit/Edit event") {
                self.open_editor(Some(item), 0, 0, false);
            } else if ui.menu_item("Edit/Duplicate") {
                self.duplicate(item);
            } else if ui.menu_item("Edit/Delete") {
                self.delete(item);
            } else if ui.menu_item("Edit/Copy") {
                self.copy();
            } else {
                return;
            }
        } else {
            return;
        }
        ui.request_frame();
    }
}
