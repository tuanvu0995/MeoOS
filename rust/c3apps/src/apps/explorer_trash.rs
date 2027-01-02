//! Files: the Trash. The view of the trash (docs/ui/ui-guide.md, "Files") with Restore, Delete permanently and
//! Empty Trash, and moving items of a folder into it. The window, its toolbar and its sidebar are explorer.rs;
//! what the Trash does on disk is `crate::trash`; texts and checks without drawing are `crate::trash_rules`.
//!
//! A dialog acts on the items captured when it opened, never on what is selected when it is answered. Nothing
//! is deleted without one, its focus is on Cancel, and Enter never deletes.
use crate::files_rules as rules;
use crate::trash::{self, Item, KernelFs, Trash, TrashError};
use crate::trash_rules;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs;
use meokit::grid_layout::GridSize;
use meokit::size;
use meokit::sys;
use searchcore::Query;
use meokit::ui::{key, theme, GridItem, GridOptions, Icon, Key, Selection, TableEvent, Ui, FILL};

/// Stands for the Trash where a folder's path is expected (the current place, the history). Not a path:
/// every path is absolute.
pub const PLACE: &str = "trash:";
/// What the path field shows there, and the sidebar row.
pub const TITLE: &str = "Trash";

// columns: 0 is Name
const COL_LOCATION: usize = 1;
const COL_DELETED: usize = 2;
/// Widths of the columns beside Name, in characters.
const LOCATION_COL_CELLS: i32 = 23;
const DELETED_COL_CELLS: i32 = 15;

/// The window shows the list (`files.view` 0) or the icon view.
const VIEW_ICONS: i32 = 1;

/// What moving items to the Trash did.
pub struct Moved {
    /// The status line, and whether it reports a failure.
    pub status: (String, bool),
    /// Items that can only be deleted for good (no Trash on their drive, or it is full) and the question
    /// to ask about them: (paths, title, message).
    pub offer: Option<(Vec<String>, String, String)>,
}

/// Move the items at `paths`, listed in the folder `dir`, to the Trash one by one. Nothing is deleted here.
pub fn move_to_trash(paths: &[String], dir: &str) -> Moved {
    let mut moved = Vec::new();
    let mut failed = Vec::new(); // (name, reason)
    let mut offer = Vec::new();
    let mut full = false;
    for path in paths {
        let name = fs::file_name(path);
        if trash_rules::holds(path, dir) {
            failed.push(format!("{}: it contains the folder that is open", name));
            continue;
        }
        match trash::trash(path) {
            Ok(()) => moved.push(name),
            Err(e) if e.can_delete_instead() => {
                full |= e == TrashError::NoSpace;
                offer.push(path.clone());
            }
            Err(e) => failed.push(format!("{}: {}", name, reason(e))),
        }
    }
    let status = if moved.is_empty() && failed.is_empty() {
        (String::new(), false)
    } else {
        let first_ok = moved.first().copied().unwrap_or("");
        let first_failed = failed.first().map(|s| s.as_str()).unwrap_or("");
        let text = trash_rules::outcome("Moved", "move", " to Trash", moved.len(), first_ok, failed.len(), first_failed);
        (text, !failed.is_empty())
    };
    let offer = offer.first().map(|first| {
        let title = trash_rules::delete_question(fs::file_name(first), offer.len());
        let message = if full { "This cannot be undone." } else { "This drive has no Trash." };
        (offer.clone(), title, String::from(message))
    });
    Moved { status, offer }
}

pub(super) fn reason(e: TrashError) -> &'static str {
    match e {
        TrashError::NotFound => "it is no longer there",
        TrashError::Denied => "permission denied",
        TrashError::NoTrashOnVolume => "the drive has no Trash",
        TrashError::NoSpace => "the disk is full",
        TrashError::CrossVolume => "it was on another drive",
        TrashError::InvalidPath => "the path is not valid",
        TrashError::PathTooLong => "the path is too long",
        TrashError::Exists => "no free name is left",
        TrashError::Io(_) => "input/output error",
    }
}

/// The question that is open in the view.
enum Ask {
    /// Right-click menu at (x, y) on a row.
    Menu(i32, i32),
    /// Delete these items for good.
    Delete(Vec<Item>),
    /// Empty the Trash: the items it held when the question was asked.
    Empty(Vec<Item>),
}

/// How the window shows things (the View menu of Files).
pub struct Look {
    pub view: i32,
    pub icon_size: i32,
    pub show_extensions: bool,
}

pub struct View {
    /// Everything in the Trash, as read by `load`.
    all: Vec<Item>,
    /// What the search field lets through of it, as listed.
    items: Vec<Item>,
    rows: Vec<Vec<String>>,
    icons: Vec<Icon>,
    sel: Selection,
    /// Column and descending; the newest is on top until the user sorts otherwise.
    sort: (usize, bool),
    show_extensions: bool,
    /// Bytes of everything in the Trash.
    total: u64,
    /// The result of the last action: (text, failed).
    message: Option<(String, bool)>,
    /// Why the Trash cannot be shown.
    error: Option<String>,
    /// The search that `items` was listed with.
    filter: String,
    ask: Option<Ask>,
    /// Something was done or selected since `take_acted`.
    acted: bool,
    /// What was restored since `take_restored`: (the item, the path it has now).
    restored: Vec<(Item, String)>,
}

impl View {
    pub fn new() -> View {
        View {
            all: Vec::new(),
            items: Vec::new(),
            rows: Vec::new(),
            icons: Vec::new(),
            sel: Selection::new(),
            sort: (COL_DELETED, true),
            show_extensions: true,
            total: 0,
            message: None,
            error: None,
            filter: String::new(),
            ask: None,
            acted: false,
            restored: Vec::new(),
        }
    }

    fn trash(home: &str) -> Trash<KernelFs> {
        Trash::new(KernelFs, home, sys::uid())
    }

    /// Read the trash again, keeping the selection. `filter` is what the search field holds. This walks
    /// every file in the trash: call it when the disk may have changed, not for a search.
    pub fn load(&mut self, home: &str, filter: &str, show_extensions: bool) {
        self.show_extensions = show_extensions;
        self.error = access_error(home);
        let trash = Self::trash(home);
        self.all = if self.error.is_none() { trash.list() } else { Vec::new() };
        self.total = if self.error.is_none() { trash.total_size() } else { 0 };
        self.search(filter);
    }

    /// List what of the trash, as last read, has `filter` in its name.
    pub fn search(&mut self, filter: &str) {
        let keep = self.selected_keys();
        self.message = None;
        let query = Query::new(filter);
        let mut buffer = String::new();
        self.items = self.all.iter().filter(|i| query.is_empty() || query.matches(i.name(), &mut buffer)).cloned().collect();
        self.filter = String::from(filter);
        self.rebuild();
        self.select(&keep);
    }

    /// True once after something was done or selected here: an older status message is then out of date.
    pub fn take_acted(&mut self) -> bool {
        core::mem::take(&mut self.acted)
    }

    /// What names the selected items, to select them again with `select`.
    pub fn selected_keys(&self) -> Vec<(String, String)> {
        self.selected().iter().map(|i| (i.volume.clone(), i.stored.clone())).collect()
    }

    pub fn select(&mut self, keys: &[(String, String)]) {
        self.sel.clear();
        for (i, item) in self.items.iter().enumerate() {
            if keys.iter().any(|(v, s)| *v == item.volume && *s == item.stored) {
                self.sel.add(i);
                if self.sel.cursor.is_none() {
                    self.sel.cursor = Some(i);
                    self.sel.anchor = Some(i);
                }
            }
        }
    }

    fn rebuild(&mut self) {
        let (col, desc) = self.sort;
        self.items.sort_by(|a, b| {
            let by_name = fs::lower(a.name()).cmp(&fs::lower(b.name()));
            let ord = match col {
                COL_LOCATION => trash_rules::location(a.original.as_deref()).cmp(&trash_rules::location(b.original.as_deref())),
                COL_DELETED => a.deleted.cmp(&b.deleted),
                _ => by_name,
            };
            let ord = if desc { ord.reverse() } else { ord };
            ord.then(by_name)
        });
        self.rows.clear();
        self.icons.clear();
        for item in &self.items {
            self.icons.push(crate::folder::icon_of(item.name(), item.is_dir));
            self.rows.push(alloc::vec![
                String::from(rules::display_name(item.name(), item.is_dir, self.show_extensions)),
                trash_rules::location(item.original.as_deref()),
                trash_rules::date(item.deleted),
            ]);
        }
    }

    fn selected(&self) -> Vec<&Item> {
        self.sel.indices().into_iter().filter_map(|i| self.items.get(i)).collect()
    }

    /// Restore and Empty Trash, at the right of the toolbar. True when Empty Trash was pressed: it takes
    /// everything, so the caller ends a search.
    pub fn toolbar(&mut self, ui: &mut Ui, home: &str) -> bool {
        if ui.tool_button_enabled("Restore", self.can_restore()) {
            self.restore(home);
        }
        ui.danger_button_enabled("Empty Trash", self.can_empty()) && self.ask_empty(home)
    }

    pub fn can_restore(&self) -> bool {
        self.sel.count() > 0
    }

    pub fn can_empty(&self) -> bool {
        !self.all.is_empty()
    }

    /// Ask before everything in the Trash goes. True when there is something to ask about.
    pub fn ask_empty(&mut self, home: &str) -> bool {
        let all = Self::trash(home).list();
        if all.is_empty() {
            return false;
        }
        self.ask = Some(Ask::Empty(all));
        true
    }

    /// The list or the icon view of the trash, with its mouse and keys. Returns a key it has no use for.
    pub fn show(&mut self, ui: &mut Ui, look: &Look) -> Option<Key> {
        if look.show_extensions != self.show_extensions {
            let keep = self.selected_keys();
            self.show_extensions = look.show_extensions;
            self.rebuild();
            self.select(&keep);
        }
        let empty = if self.error.is_some() {
            "The Trash cannot be opened"
        } else if !self.filter.is_empty() {
            "Nothing in the Trash matches"
        } else {
            "Trash is empty"
        };
        let event = if look.view == VIEW_ICONS || self.items.is_empty() {
            let items: Vec<GridItem> = self.rows.iter().zip(&self.icons).map(|(row, &icon)| GridItem { name: &row[0], icon, dim: false }).collect();
            let mut options = GridOptions::new(GridSize::from_setting(look.icon_size));
            options.empty = Some(empty);
            ui.icon_grid(&items, &mut self.sel, options, FILL).event
        } else {
            let columns = [
                ("Name", FILL, false),
                ("Original location", LOCATION_COL_CELLS * theme::CELL_W, false),
                ("Deleted", DELETED_COL_CELLS * theme::CELL_W, false),
            ];
            let mark = (self.sort != (COL_DELETED, true)).then_some(self.sort);
            ui.table_multi(&columns, &self.rows, &self.icons, &mut self.sel, mark, FILL)
        };
        match event {
            TableEvent::Select(_) => self.clear_message(),
            TableEvent::Header(column) if column <= COL_DELETED => {
                let keep = self.selected_keys();
                self.sort = if self.sort.0 == column { (column, !self.sort.1) } else { (column, column == COL_DELETED) };
                self.rebuild();
                self.select(&keep);
            }
            TableEvent::Menu(Some(_)) => self.ask = Some(Ask::Menu(ui.mouse.0, ui.mouse.1)),
            TableEvent::Key(k) => match k.code {
                key::DELETE => self.ask_delete(),
                key::ESC => {
                    self.sel.clear();
                    self.clear_message();
                }
                _ => return Some(k),
            },
            _ => {}
        }
        None
    }

    fn clear_message(&mut self) {
        self.message = None;
        self.acted = true;
    }

    fn ask_delete(&mut self) {
        let items: Vec<Item> = self.selected().into_iter().cloned().collect();
        if !items.is_empty() {
            self.ask = Some(Ask::Delete(items));
        }
    }

    pub fn restore(&mut self, home: &str) {
        let trash = Self::trash(home);
        let (mut done, mut failed) = (Vec::new(), Vec::new());
        let mut restored = Vec::new();
        for item in self.selected() {
            match trash.restore(item) {
                Ok(path) => {
                    done.push(String::from(fs::file_name(&path)));
                    restored.push((item.clone(), path));
                }
                Err(e) => failed.push(format!("{}: {}", item.name(), reason(e))),
            }
        }
        let first_ok = done.first().map(|s| s.as_str()).unwrap_or("");
        let first_failed = failed.first().map(|s| s.as_str()).unwrap_or("");
        let text = trash_rules::outcome("Restored", "restore", "", done.len(), first_ok, failed.len(), first_failed);
        let bad = !failed.is_empty();
        self.restored.append(&mut restored);
        self.report(home, text, bad);
    }

    pub fn take_restored(&mut self) -> Vec<(Item, String)> {
        core::mem::take(&mut self.restored)
    }

    /// Read the trash again and say what the action did. A search stays as it is.
    fn report(&mut self, home: &str, text: String, failed: bool) {
        let filter = self.filter.clone();
        self.load(home, &filter, self.show_extensions);
        self.message = Some((text, failed));
        self.acted = true;
    }

    /// Delete `items` for good: what a confirmed dialog was opened for.
    fn delete(&mut self, items: &[Item], home: &str) {
        let trash = Self::trash(home);
        let mut done = 0;
        let mut failed = Vec::new();
        for item in items {
            match trash.delete(item) {
                Ok(()) => done += 1,
                Err(e) => failed.push(format!("{}: {}", item.name(), reason(e))),
            }
        }
        let first_ok = items.first().map(|i| i.name()).unwrap_or("");
        let first_failed = failed.first().map(|s| s.as_str()).unwrap_or("");
        let text = trash_rules::outcome("Deleted", "delete", "", done, first_ok, failed.len(), first_failed);
        let bad = !failed.is_empty();
        self.report(home, text, bad);
    }

    /// The menu or dialog that is open. Call last in the frame. True when it has just closed.
    pub fn dialogs(&mut self, ui: &mut Ui, home: &str) -> bool {
        match self.ask.take() {
            None => return false,
            Some(Ask::Menu(x, y)) => {
                let items = ["Restore", "-", "Delete permanently\tShift+Del"];
                match ui.popup_menu(x, y, &items) {
                    None => self.ask = Some(Ask::Menu(x, y)),
                    Some(Some(0)) => self.restore(home),
                    Some(Some(2)) => self.ask_delete(),
                    Some(_) => {}
                }
            }
            Some(Ask::Delete(items)) => {
                let title = trash_rules::delete_question(items.first().map(|i| i.name()).unwrap_or(""), items.len());
                match ui.dialog_danger(&title, "This cannot be undone.", &["Cancel", "Delete"]) {
                    None => self.ask = Some(Ask::Delete(items)),
                    Some(1) => self.delete(&items, home),
                    Some(_) => {}
                }
            }
            Some(Ask::Empty(items)) => match ui.dialog_danger("Empty Trash?", "This cannot be undone.", &["Cancel", "Empty Trash"]) {
                None => self.ask = Some(Ask::Empty(items)),
                Some(1) => self.delete(&items, home),
                Some(_) => {}
            },
        }
        self.ask.is_none()
    }

    /// The status bar: (left, right, error).
    pub fn status(&self) -> (String, String, bool) {
        let total = if self.all.is_empty() { String::new() } else { size::short(self.total) };
        if let Some(error) = &self.error {
            return (error.clone(), String::new(), true);
        }
        if let Some((text, bad)) = &self.message {
            return (text.clone(), total, *bad);
        }
        let n = self.items.len();
        let mut text = format!("{} item{}", n, if n == 1 { "" } else { "s" });
        if self.sel.count() > 0 {
            text.push_str(&format!(", {} selected", self.sel.count()));
        }
        (text, total, false)
    }
}

/// Why the trash of this home folder cannot be read; `None` when it can, or does not exist yet.
fn access_error(home: &str) -> Option<String> {
    let folder = fs::join(home, ".trash");
    for path in [String::from(home), folder.clone(), fs::join(&folder, "files"), fs::join(&folder, "info")] {
        if let Err(e) = fs::read_dir(&path) {
            // ENOENT: nothing has been put into this trash yet
            if e.0 != -2 {
                return Some(format!("Cannot open the Trash: {}", e.message()));
            }
        }
    }
    None
}
