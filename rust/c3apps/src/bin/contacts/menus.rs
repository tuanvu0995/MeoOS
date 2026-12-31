//! The File and Edit menus. Window and Help, "Close window" and "Quit" are the system's.

use super::{App, Next};
use meokit::ui::{EditCommand, Menu, Ui};

/// The Edit items that the text field with the keyboard carries out.
const EDITS: [(&str, EditCommand); 6] = [
    ("Edit/Undo", EditCommand::Undo),
    ("Edit/Redo", EditCommand::Redo),
    ("Edit/Cut", EditCommand::Cut),
    ("Edit/Copy", EditCommand::Copy),
    ("Edit/Paste", EditCommand::Paste),
    ("Edit/Select all", EditCommand::SelectAll),
];

impl App {
    /// Declares the menus. Call it first in every frame.
    pub(super) fn menus(&mut self, ui: &mut Ui) {
        let picked = self.picked().is_some();
        let viewing = self.editing.is_none();
        // the text fields handle these keys themselves
        let can = ui.edit_state();
        ui.menubar(
            "Contacts",
            &[
                Menu::new("File")
                    .item("New contact", "Ctrl+N")
                    .sep()
                    .item("Import...", "Ctrl+O")
                    .enabled(viewing)
                    .item("Export contact...", "")
                    .enabled(picked && viewing)
                    .item("Export all...", "")
                    .enabled(!self.store.contacts.is_empty() && viewing)
                    .sep()
                    .item_hint("Delete contact", "Del")
                    .enabled(picked && viewing),
                Menu::new("Edit")
                    .item_hint("Undo", "Ctrl+Z")
                    .enabled(can.undo)
                    .item_hint("Redo", "Ctrl+Shift+Z")
                    .enabled(can.redo)
                    .sep()
                    .item_hint("Cut", "Ctrl+X")
                    .enabled(can.cut)
                    .item_hint("Copy", "Ctrl+C")
                    .enabled(can.copy)
                    .item_hint("Paste", "Ctrl+V")
                    .enabled(can.paste)
                    .item_hint("Select all", "Ctrl+A")
                    .enabled(can.select_all)
                    .sep()
                    .item("Edit contact", "Ctrl+E")
                    .enabled(picked && viewing)
                    .item("Find", "Ctrl+F"),
            ],
        );
    }

    /// Does what was chosen from a menu or by its shortcut.
    pub(super) fn menu_choices(&mut self, ui: &mut Ui) {
        if ui.menu_item("File/New contact") {
            self.leave(ui, Next::New);
        } else if ui.menu_item("File/Import...") {
            self.pick_import();
        } else if ui.menu_item("File/Export contact...") {
            if let Some(file) = self.picked() {
                self.pick_export(Some(file));
            }
        } else if ui.menu_item("File/Export all...") {
            self.pick_export(None);
        } else if ui.menu_item("File/Delete contact") {
            self.ask_delete();
        } else if ui.menu_item("Edit/Edit contact") {
            self.edit_picked();
        } else if ui.menu_item("Edit/Find") {
            self.find = true;
        } else if let Some(&(_, command)) = EDITS.iter().find(|(path, _)| ui.menu_item(path)) {
            ui.edit_command(command);
        } else {
            return;
        }
        ui.request_frame();
    }
}
