//! The menus of Files (docs/ui/ui-guide.md, "Files and Editor"): the window's menu bar and the right-click menu
//! of the items and of the empty space. Where an item stands in the right-click menu is one table here.

use super::*;
use meokit::ui::Menu;

/// The program of the Terminal app.
const TERMINAL: &str = "terminal";

#[derive(Clone, Copy, PartialEq)]
enum Item {
    Open,
    NewTab,
    ShowInFolder,
    OpenWith,
    Pin,
    Terminal,
    Preview,
    Share,
    Copy,
    Cut,
    Paste,
    CopyPath,
    Rename,
    Duplicate,
    Compress,
    Extract,
    Trash,
    Info,
    New,
    SelectAll,
    Refresh,
}

/// The right-click menu on an item, and on empty space: groups, with a line between those that have something
/// to show.
const ON_ITEMS: &[&[Item]] = &[
    &[Item::Open, Item::NewTab, Item::OpenWith, Item::ShowInFolder, Item::Pin, Item::Terminal, Item::Preview, Item::Share],
    &[Item::Cut, Item::Copy, Item::Paste, Item::CopyPath, Item::Rename, Item::Duplicate],
    &[Item::Compress, Item::Extract],
    &[Item::Trash],
    &[Item::Info],
];
const ON_EMPTY: &[&[Item]] = &[&[Item::New], &[Item::Paste, Item::CopyPath], &[Item::Terminal], &[Item::SelectAll, Item::Refresh]];

/// What a row of the menu does.
#[derive(Clone, Copy)]
enum Act {
    None,
    Item(Item),
    New(usize),
    With(&'static assoc::App),
}

/// The rows as `popup_menu` takes them, and what each does.
#[derive(Default)]
struct Rows {
    text: Vec<String>,
    acts: Vec<Act>,
}

impl Rows {
    fn push(&mut self, text: impl Into<String>, act: Act) {
        self.text.push(text.into());
        self.acts.push(act);
    }
}

impl State {
    /// The rows that `item` puts into the menu as things are now; none when it does not apply.
    fn rows_of(&self, item: Item, rows: &mut Rows) {
        let picked = self.folder.selected_entries();
        let one = self.folder.selected_entry();
        let one_folder = one.filter(|e| e.is_dir);
        // on a read-only drive what would change something is there, and off
        let changes = matches!(item, Item::Cut | Item::Paste | Item::Rename | Item::Duplicate | Item::Compress | Item::Extract | Item::Trash | Item::New);
        let off = changes && self.read_only();
        let label = match item {
            Item::Open if one.is_some() => "Open",
            Item::NewTab if one_folder.is_some() && !self.strip.tabs.is_full() => "Open in new tab",
            Item::ShowInFolder if one.is_some() && self.folder.searching() => "Show in folder",
            Item::OpenWith if !picked.is_empty() && picked.iter().all(|e| !e.is_dir) => {
                let names: Vec<&str> = picked.iter().map(|e| fs::file_name(&e.name)).collect();
                let apps = assoc::common_apps(&names);
                if !apps.is_empty() {
                    rows.push(">Open with", Act::None);
                    for app in apps {
                        rows.push(format!(".{}", app.name), Act::With(app));
                    }
                }
                return;
            }
            Item::Pin if one_folder.is_some() => {
                let path = fs::join(&self.folder.dir, &one_folder.map(|e| e.name.as_str()).unwrap_or_default());
                if self.pins.iter().any(|p| p.0 == path) { "Unpin" } else { "Pin to sidebar" }
            }
            // of the folder clicked, or on the empty space of the one shown
            Item::Terminal if (one_folder.is_some() || self.folder.sel.count() == 0) && assoc::installed(TERMINAL) => "Open in Terminal",
            Item::Preview if one.is_some() => "Preview\tSpace",
            Item::Share if one_folder.is_some() => "Share...",
            Item::Copy => "Copy\tCtrl+C",
            Item::Cut => "Cut\tCtrl+X",
            Item::Paste if clipboard_files().is_some() && !self.folder.searching() => "Paste\tCtrl+V",
            Item::Paste => "!Paste\tCtrl+V",
            Item::CopyPath => "Copy path",
            Item::Rename if one.is_some() => "Rename\tF2",
            Item::Duplicate => "Duplicate\tCtrl+D",
            Item::Compress if assoc::installed(assoc::ARCHIVER.program) => "Compress",
            Item::Extract if assoc::installed(assoc::ARCHIVER.program) && one.is_some_and(|e| !e.is_dir && assoc::is_archive(fs::file_name(&e.name))) => "Extract here",
            Item::Trash => "Move to Trash\tDel",
            Item::Info => "Info\tCtrl+I",
            Item::New if !self.folder.searching() && off => return rows.push("!New", Act::None),
            Item::New if !self.folder.searching() => {
                rows.push(">New", Act::None);
                for (kind, new) in assoc::NEW_TYPES.iter().enumerate() {
                    if kind == 0 {
                        rows.push(format!(".{}\tCtrl+Shift+N", new.0), Act::New(kind));
                        rows.push(".-", Act::None);
                    } else {
                        rows.push(format!(".{}", new.0), Act::New(kind));
                    }
                }
                return;
            }
            Item::SelectAll => "Select all\tCtrl+A",
            Item::Refresh => "Refresh\tCtrl+R",
            Item::Open | Item::NewTab | Item::ShowInFolder | Item::New | Item::OpenWith | Item::Pin | Item::Terminal | Item::Preview | Item::Share | Item::Rename | Item::Compress | Item::Extract => return,
        };
        if off {
            rows.push(format!("!{}", label.trim_start_matches('!')), Act::Item(item));
        } else {
            rows.push(label, Act::Item(item));
        }
    }

    /// A Terminal window with its shell in `folder`, by default the folder shown.
    fn open_terminal(&mut self, folder: Option<String>) {
        let folder = folder.unwrap_or_else(|| self.folder.dir.clone());
        if sys::launch_args(TERMINAL, &[folder.as_str()]).is_err() {
            self.folder.fail(String::from("Terminal could not be opened"));
        }
    }

    /// Draw the right-click menu at (x, y) and do what was chosen; `on_row`: it was opened on an item.
    pub(super) fn context_menu(&mut self, ui: &mut Ui, x: i32, y: i32, on_row: bool) {
        let mut rows = Rows::default();
        for group in if on_row && self.folder.sel.count() > 0 { ON_ITEMS } else { ON_EMPTY } {
            let start = rows.text.len();
            for &item in *group {
                self.rows_of(item, &mut rows);
            }
            if start > 0 && rows.text.len() > start {
                rows.text.insert(start, String::from("-"));
                rows.acts.insert(start, Act::None);
            }
        }
        let items: Vec<&str> = rows.text.iter().map(|s| s.as_str()).collect();
        let Some(choice) = ui.popup_menu(x, y, &items) else { return };
        self.modal = Modal::None;
        self.folder.focus_table = true;
        match choice.and_then(|i| rows.acts.get(i).copied()).unwrap_or(Act::None) {
            Act::None => {}
            Act::New(kind) => self.new_item(kind),
            Act::With(app) => self.open_with(app),
            Act::Item(item) => self.menu_chose(ui, item, on_row),
        }
    }

    fn menu_chose(&mut self, ui: &mut Ui, item: Item, on_row: bool) {
        let path = self.folder.selected_entry().map(|e| fs::join(&self.folder.dir, &e.name));
        match item {
            Item::Open => self.open_selected(),
            Item::NewTab => {
                if let Some(path) = path {
                    self.open_in_tab(ui, &path);
                }
            }
            Item::ShowInFolder => {
                if let Some(path) = path {
                    self.show_in_folder(&path);
                }
            }
            Item::Pin => {
                if let Some(path) = path {
                    self.toggle_pin(&path);
                    ui.request_frame();
                }
            }
            Item::Terminal => self.open_terminal(path.filter(|_| on_row)),
            Item::Preview => self.preview.open(),
            Item::Share => {
                if let Some(path) = path {
                    self.share = Some(super::super::sharedialog::Dialog::new(&path));
                    ui.request_frame();
                }
            }
            Item::Copy => self.clip(false),
            Item::Cut => self.clip(true),
            Item::Paste => self.paste(),
            Item::CopyPath => self.copy_path(),
            Item::Rename => self.ask_rename(),
            Item::Duplicate => self.duplicate(),
            Item::Compress => self.compress(),
            Item::Extract => self.extract_here(),
            Item::Trash => self.trash_selected(),
            Item::Info => self.show_info(),
            Item::SelectAll => self.folder.sel.select_all(self.folder.entries.len()),
            Item::Refresh => self.refresh_now(),
            Item::OpenWith | Item::New => {} // their rows are in the submenu
        }
    }

    /// The window's menus and what they do: what the toolbar, the right-click menu and the keys do too. Their
    /// shortcuts are shown only; the keys are handled where the other keys are.
    pub(super) fn menus(&mut self, ui: &mut Ui) {
        let trash = self.folder.in_place();
        let count = if trash { 0 } else { self.folder.sel.count() };
        let one_folder = count == 1 && self.folder.selected_entry().is_some_and(|e| e.is_dir);
        let here = !trash && self.missing.is_none();
        let here = here && !self.folder.gone;
        let in_folder = here && !self.folder.searching();
        let writable = !self.read_only();
        let drive = self.current_drive().map(|d| d.disk);
        let eject = drive.is_some_and(|disk| !self.disk_busy(disk));
        let naming = matches!(self.modal, Modal::Rename(_));
        let (view, size, sort) = (self.folder.view, self.folder.icon_size, self.folder.sort.0);
        let mut file = Menu::new("File")
            .item_hint("New folder", "Ctrl+Shift+N")
            .enabled(in_folder && writable)
            .item_hint("New window", "")
            .item("New tab", "Ctrl+T")
            .enabled(!self.strip.tabs.is_full());
        if self.strip.tabs.len() > 1 {
            file = file.item("Close tab", "Leader+W");
        }
        // while it can be chosen the paw and E are its; Ctrl+E stays the second key of Rename
        file = file.item("Eject", "Leader+E").enabled(eject);
        ui.menubar(
            "Files",
            &[
                file.sep()
                    .item_hint("Open", "")
                    .enabled(count == 1)
                    .item_hint("Rename", "F2")
                    .enabled(count == 1 && writable)
                    .item_hint("Duplicate", "Ctrl+D")
                    .enabled(count > 0 && writable)
                    .item_hint("Info", "Ctrl+I")
                    .enabled(count > 0)
                    .item_hint("Share...", "")
                    .enabled(one_folder)
                    .item_hint("Compress", "")
                    .enabled(count > 0 && writable && assoc::installed(assoc::ARCHIVER.program))
                    .sep()
                    .item_hint("Move to Trash", "Del")
                    .enabled(count > 0 && writable)
                    .item_hint("Restore", "")
                    .enabled(trash && self.trash.can_restore())
                    .item_hint("Empty Trash", "")
                    .enabled(trash && self.trash.can_empty()),
                Menu::new("Edit")
                    .item_hint("Undo", "Ctrl+Z")
                    .enabled(!naming && self.undo.history.can(Way::Undo))
                    .item_hint("Redo", "Ctrl+Shift+Z")
                    .enabled(!naming && self.undo.history.can(Way::Redo))
                    .sep()
                    .item_hint("Cut", "Ctrl+X")
                    .enabled(count > 0 && writable)
                    .item_hint("Copy", "Ctrl+C")
                    .enabled(count > 0)
                    .item_hint("Paste", "Ctrl+V")
                    .enabled(in_folder && writable)
                    .item_hint("Copy path", "")
                    .enabled(here)
                    .sep()
                    .item_hint("Select all", "Ctrl+A")
                    .enabled(here),
                Menu::new("View")
                    .check("List", "", view == VIEW_LIST)
                    .check("Icons", "", view == VIEW_ICONS)
                    .sep()
                    .check("Small icons", "", size == 0)
                    .check("Normal icons", "", size == 1)
                    .check("Large icons", "", size == 2)
                    .sep()
                    .check("Sort by name", "", sort == COL_NAME)
                    .check("Sort by size", "", sort == COL_SIZE)
                    .check("Sort by modified", "", sort == COL_MODIFIED)
                    .sep()
                    .check("Hidden files", "Ctrl+H", self.folder.show_hidden)
                    .check("File extensions", "", self.folder.show_extensions)
                    .sep()
                    .item_hint("Refresh", "Ctrl+R"),
                Menu::new("Go")
                    .item_hint("Home", "Alt+Home")
                    .item_hint("Trash", "")
                    .item_hint("Go to path...", "Ctrl+L")
                    .sep()
                    .item_hint("Open in Terminal", "")
                    .enabled(here && assoc::installed(TERMINAL)),
            ],
        );
        if ui.menu_item("File/New tab") {
            self.new_tab(ui);
        }
        if ui.menu_item("File/Close tab") {
            self.close_tab(ui, self.strip.tabs.active());
        }
        if ui.menu_item("File/New folder") {
            self.new_item(0);
        }
        if ui.menu_item("File/New window") {
            let dir = if trash { self.folder.home.clone() } else { self.folder.dir.clone() };
            if sys::launch_args("explorer", &[dir.as_str()]).is_err() {
                self.folder.fail(String::from("A new window could not be opened"));
            }
        }
        if ui.menu_item("File/Eject") {
            if let Some(disk) = drive {
                self.eject(ui, disk);
            }
        }
        if ui.menu_item("File/Open") {
            self.open_selected();
        }
        if ui.menu_item("File/Duplicate") {
            self.duplicate();
        }
        if ui.menu_item("File/Rename") {
            self.ask_rename();
        }
        if ui.menu_item("File/Info") {
            self.show_info();
        }
        if ui.menu_item("File/Share...") {
            if let Some(e) = self.folder.selected_entry() {
                self.share = Some(super::super::sharedialog::Dialog::new(&fs::join(&self.folder.dir, &e.name)));
                ui.request_frame();
            }
        }
        if ui.menu_item("File/Compress") {
            self.compress();
        }
        if ui.menu_item("File/Move to Trash") {
            self.trash_selected();
        }
        if ui.menu_item("File/Restore") {
            self.trash.restore(&self.folder.home);
            ui.request_frame();
        }
        if ui.menu_item("File/Empty Trash") && self.trash.ask_empty(&self.folder.home) {
            ui.request_frame();
        }
        for (item, way) in [("Edit/Undo", Way::Undo), ("Edit/Redo", Way::Redo)] {
            if ui.menu_item(item) {
                self.step_history(way);
                ui.request_frame();
            }
        }
        if ui.menu_item("Edit/Cut") {
            self.clip(true);
        }
        if ui.menu_item("Edit/Copy") {
            self.clip(false);
        }
        if ui.menu_item("Edit/Paste") {
            self.paste();
        }
        if ui.menu_item("Edit/Copy path") {
            self.copy_path();
        }
        if ui.menu_item("Edit/Select all") {
            self.folder.sel.select_all(self.folder.entries.len());
        }
        for (item, to) in [("View/List", VIEW_LIST), ("View/Icons", VIEW_ICONS)] {
            if ui.menu_item(item) && self.folder.view != to {
                self.folder.view = to;
                self.folder.save_view();
                self.folder.focus_table = true;
                ui.reveal_selection();
            }
        }
        for (i, item) in ["View/Small icons", "View/Normal icons", "View/Large icons"].into_iter().enumerate() {
            if ui.menu_item(item) {
                self.folder.icon_size = i as i32;
                self.folder.save_view();
                ui.reveal_selection();
            }
        }
        for (item, col) in [("View/Sort by name", COL_NAME), ("View/Sort by size", COL_SIZE), ("View/Sort by modified", COL_MODIFIED)] {
            if ui.menu_item(item) && self.folder.sort.0 != col {
                self.folder.set_sort(col);
            }
        }
        if ui.menu_item("View/Hidden files") {
            self.folder.toggle_hidden();
        }
        if ui.menu_item("View/File extensions") {
            self.folder.show_extensions = !self.folder.show_extensions;
            self.folder.save_view();
            self.folder.reload();
        }
        if ui.menu_item("View/Refresh") {
            self.refresh_now();
        }
        if ui.menu_item("Go/Home") {
            self.folder.home();
        }
        if ui.menu_item("Go/Trash") {
            self.folder.navigate(trashview::PLACE);
            self.folder.focus_table = true;
        }
        if ui.menu_item("Go/Open in Terminal") {
            self.open_terminal(None);
        }
        if ui.menu_item("Go/Go to path...") {
            self.folder.focus_path = true;
            ui.request_frame();
        }
    }
}
