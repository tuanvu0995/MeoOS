//! Files: browse folders, sort, search, create, rename, delete, copy and move files and folders, and open
//! files in Editor. The folder view itself is crate::folder. Delete moves to the Trash, which explorer_trash.rs shows. The window follows the Files pattern of docs/ui/design-system.md: toolbar (back,
//! forward, up, path, search), sidebar (Places, Devices), table (Name, Size), status bar. Everything is
//! reachable with the mouse (toolbar, menus, right-click menu, column headers) and with the keyboard
//! (arrows, Enter, Backspace, Delete, Ctrl+C/X/V, typing a name).
//! Several items can be selected (Ctrl+click, Shift+click, Shift+arrows, Ctrl+A) and deleted, copied
//! or moved together. A paste runs in the background with a window of its own (transfers.rs).
//!
//! Rule: an action that asks first (delete, rename) acts on what was captured when its dialog opened,
//! never on the selection at the time the dialog is answered (see docs/ui/ui-guide.md, "Dialogs").
use super::explorer_preview::{self as preview, Preview};
use super::explorer_trash as trashview;
use crate::transfers::Transfers;
use crate::trash_rules;
use crate::undo::Way;
use meokit::fs::{self, Entry};
use meokit::sys;
use crate::{apps::info, assoc};
use crate::files_rules as rules;
use crate::previews::Previews;
use crate::folder::{Folder, Sidebar, COL_MODIFIED, COL_NAME, COL_SIZE, VIEW_ICONS, VIEW_LIST};
use meokit::settings;
use meokit::ui::{self, key, theme, CloseReason, Icon, TableEvent, TwoWindows, Ui, MOD_ALT, MOD_CTRL, MOD_LEADER, MOD_SHIFT};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::gfx::{font_height, text_width, Font};

#[path = "explorer_drag.rs"]
mod drag;
#[path = "explorer_drives.rs"]
mod drives;
#[path = "explorer_menu.rs"]
mod menu;
#[path = "explorer_search.rs"]
mod search;
#[path = "explorer_tabs.rs"]
mod tabs;
#[path = "explorer_undo.rs"]
mod undo;

/// First line of the clipboard text when it holds files to copy or move; then a line "copy" or "cut",
/// then one absolute path per line.
pub(crate) const CLIP_TAG: &str = "c3os-files";

/// How long after handing the Archiver a job the folder is looked at, and how often in that time.
const ARCHIVER_WATCH_MS: u32 = 2000;
const ARCHIVER_LOOK_MS: u32 = 250;

#[derive(PartialEq, Clone)]
enum Modal {
    None,
    /// The name (in the current folder) of the item to rename, captured when the prompt opened.
    Rename(String),
    /// The paths to delete for good, captured when the dialog opened, its question and the line under it.
    ConfirmDelete(Vec<String>, String, String),
    /// Right-click menu at (x, y); true when it was opened on a row.
    Menu(i32, i32, bool),
    /// The menu of a pinned folder's row, at (x, y).
    PinMenu(i32, i32, String),
    /// The menu of a drive's row, at (x, y), with its disk and partition.
    DriveMenu(i32, i32, (u32, u32)),
}

struct State {
    /// The folder shown: its items, the history, the selection and how it is looked at.
    folder: Folder,
    /// The paths that were cut and not yet pasted: drawn faded.
    cut: Vec<String>,
    modal: Modal,
    /// What is shown while the folder view is in the Trash.
    trash: trashview::View,
    /// A new item was just made: scroll to it.
    reveal_new: bool,
    /// Did the window have the focus at the last frame?
    had_focus: bool,
    /// A job just went to the Archiver; the folder is looked at until `watch_until`, last at `looked_at`.
    watch: bool,
    watch_until: Option<u32>,
    looked_at: u32,
    /// The thumbnails of the icon view.
    previews: Previews,
    preview: Preview,
    /// The second window is the preview, not the transfers.
    side_is_preview: bool,
    /// The pastes under way, and their window.
    transfers: Transfers,
    /// The "Share" dialog of a folder, while it is open.
    share: Option<super::sharedialog::Dialog>,
    input: String,
    drag: drag::Drag,
    undo: undo::Undo,
    search: search::Search,
    strip: tabs::Strip,
    /// The pinned folders and whether each is there; `pins_read`: of which change and view they were read.
    pins: Vec<(String, bool)>,
    pins_read: Option<(i32, u32)>,
    /// The pinned folder that was clicked and is not there, with the folder read it was clicked in.
    missing: Option<(String, u32)>,
    drives: drives::Drives,
    /// The sidebar had the keyboard in the last frame.
    side_keys: bool,
}

/// The files on the clipboard, as Files and the desktop put them there: (is a move, source paths).
pub(crate) fn clipboard_files() -> Option<(bool, Vec<String>)> {
    let c = sys::clipboard_get();
    let mut it = c.split('\n');
    if it.next() != Some(CLIP_TAG) {
        return None;
    }
    let cut = it.next()? == "cut";
    let paths: Vec<String> = it.filter(|p| p.starts_with('/')).map(String::from).collect();
    if paths.is_empty() {
        None
    } else {
        Some((cut, paths))
    }
}

impl State {

    /// Read the trash if the view went to it since it was last read. Called before each use, as going there
    /// only notes that it is wanted: the folder logic knows nothing of the Trash.
    fn sync_trash(&mut self) {
        if self.folder.take_entered_place() {
            self.trash.load(&self.folder.home, &self.folder.filter, self.folder.show_extensions);
        }
    }

    /// The icon view, with the name field in the cell while an item is renamed. Its events are those of the
    /// list, so both views share every action.
    fn icon_view(&mut self, ui: &mut Ui, faded: &[bool]) -> TableEvent {
        let renaming = match &self.modal {
            Modal::Rename(old) => self.folder.entries.iter().position(|e| e.name == *old),
            _ => None,
        };
        let response = self.folder.icons(ui, faded, renaming.map(|i| (i, &mut self.input)), Some(&mut self.previews));
        if renaming.is_some() {
            if response.renamed {
                if self.submit_prompt() {
                    self.modal = Modal::None;
                    self.folder.focus_table = true;
                }
            } else if matches!(ui.key_pressed(), Some(k) if k.code == key::ESC)
                || matches!(response.event, TableEvent::Select(_) | TableEvent::Menu(_) | TableEvent::Open(_))
            {
                self.modal = Modal::None;
                self.folder.focus_table = true;
                self.folder.status.clear();
                self.folder.status_err = false;
                return TableEvent::None;
            }
        }
        response.event
    }

    fn toggle_preview(&mut self) {
        if self.preview.is_open() {
            self.preview.close();
        } else if self.folder.selected_entry().is_some() {
            self.preview.open();
        }
    }

    /// The preview goes to the item `by` places further, and the selection with it.
    fn step_preview(&mut self, by: isize) {
        let Some(at) = self.folder.sel.cursor else { return };
        let to = at.saturating_add_signed(by).min(self.folder.entries.len().saturating_sub(1));
        self.folder.sel.set(to);
        self.reveal_new = true;
    }

    /// While a paste runs, logging out, shutting down and restarting wait for it (docs/ui/lifecycle.md). This
    /// window stays until the paste's own window is there to hold, then goes.
    fn follow_close_request(&mut self, ui: &mut Ui) {
        let pasting = self.transfers.under_way().is_some();
        ui.intercept_close(pasting);
        if ui.close_requested() {
            match ui.close_reason() {
                CloseReason::Close => ui.close(),
                _ => self.transfers.hold(ui),
            }
        }
        if self.transfers.handed_over() {
            ui.close();
        } else if self.transfers.holding() {
            ui.request_frame();
        }
    }

    fn open_selected(&mut self) {
        if let Some(e) = self.folder.selected_entry().cloned() {
            let path = fs::join(&self.folder.dir, &e.name);
            if e.is_dir {
                self.folder.navigate(&path);
            } else {
                match assoc::open_file(&path) {
                    Ok(app) if app.program == assoc::ARCHIVER.program => self.extracting(fs::file_name(&path)),
                    Ok(app) => self.folder.ok(format!("Opened {} in {}", fs::file_name(&path), app.name)),
                    Err(message) => self.folder.fail(message),
                }
            }
        }
    }

    /// "Open with" for what is selected.
    fn open_with(&mut self, app: &assoc::App) {
        let paths = self.selected_paths();
        match assoc::open_with(app, &paths) {
            Ok(()) => self.folder.ok(match paths.as_slice() {
                [one] => format!("Opened {} in {}", fs::file_name(one), app.name),
                n => format!("Opened {} items in {}", n.len(), app.name),
            }),
            Err(message) => self.folder.fail(message),
        }
    }

    fn selected_paths(&self) -> Vec<String> {
        self.folder.selected_entries().into_iter().map(|e| fs::join(&self.folder.dir, &e.name)).collect()
    }

    /// A second copy of each selected item beside it, named as a Ctrl drag onto its own folder names it.
    fn duplicate(&mut self) {
        if self.read_only() {
            return;
        }
        let mut paths = self.selected_paths();
        // one paste for each folder: search results lie in several
        while let Some(into) = paths.first().map(|p| fs::parent(p)) {
            let (here, others): (Vec<String>, Vec<String>) = paths.into_iter().partition(|p| fs::parent(p) == into);
            paths = others;
            if let Err(m) = self.transfers.paste(&here, &into, false) {
                return self.folder.fail(m);
            }
        }
    }

    /// Put the paths of the selected items on the clipboard as text, one a line; of the folder when nothing is
    /// selected.
    fn copy_path(&mut self) {
        let mut paths = self.selected_paths();
        if paths.is_empty() {
            paths.push(self.folder.dir.clone());
        }
        // a line break in a name would give two lines, which a terminal takes as two commands
        if paths.iter().any(|p| p.chars().any(|c| c.is_control())) {
            return self.folder.fail(String::from("Cannot copy a path with control characters in it"));
        }
        if !sys::clipboard_set(&paths.join("\n")) {
            return self.folder.fail(String::from("Cannot use the clipboard: it refused the text"));
        }
        self.cut.clear();
        self.folder.ok(match paths.len() {
            1 => String::from("Copied the path"),
            n => format!("Copied {} paths", n),
        });
    }

    fn extracting(&mut self, name: &str) {
        self.watch = true;
        self.folder.ok(format!("Extracting {}", name));
    }

    /// Have the Archiver extract the selected archive beside itself.
    fn extract_here(&mut self) {
        if self.read_only() {
            return;
        }
        let Some(e) = self.folder.selected_entry().cloned() else { return };
        let path = fs::join(&self.folder.dir, &e.name);
        match sys::launch_args(assoc::ARCHIVER.program, &assoc::open_args(&assoc::ARCHIVER, &path, true)) {
            Ok(()) => self.extracting(fs::file_name(&e.name)),
            Err(_) => self.folder.fail(format!("Cannot extract {}: Archiver could not be started", fs::file_name(&e.name))),
        }
    }

    /// Have the Archiver pack what is selected.
    fn compress(&mut self) {
        if self.read_only() {
            return;
        }
        let paths: Vec<String> = self.folder.selected_entries().into_iter().map(|e| fs::join(&self.folder.dir, &e.name)).collect();
        if paths.is_empty() {
            return;
        }
        match sys::launch_args(assoc::ARCHIVER.program, &assoc::compress_args(&paths)) {
            Ok(()) => {
                self.watch = true;
                self.folder.ok(String::from("Compressing"));
            }
            Err(Some(sys::LineError::TooLong)) => self.folder.fail(String::from("Too many items to compress at once")),
            Err(Some(_)) => self.folder.fail(String::from("Cannot compress: a name cannot be passed to Archiver")),
            Err(None) => self.folder.fail(String::from("Cannot compress: Archiver could not be started")),
        }
    }

    /// The Info window of what is selected.
    fn show_info(&mut self) {
        let paths: Vec<String> = self.folder.selected_entries().into_iter().map(|e| fs::join(&self.folder.dir, &e.name)).collect();
        if paths.is_empty() {
            return;
        }
        let refs: Vec<&str> = paths.iter().map(|p| p.as_str()).collect();
        match info::open(&refs) {
            Ok(()) => {}
            Err(Some(sys::LineError::TooLong)) => self.folder.fail(String::from("Too many items for one Info window")),
            Err(_) => self.folder.fail(String::from("Info could not be opened")),
        }
    }

    /// Ask before deleting what is selected now. The dialog keeps the paths: the answer deletes those.
    fn ask_delete(&mut self) {
        if self.read_only() {
            return;
        }
        let list: Vec<Entry> = self.folder.selected_entries().into_iter().cloned().collect();
        let paths: Vec<String> = list.iter().map(|e| fs::join(&self.folder.dir, &e.name)).collect();
        if let Some(first) = list.first() {
            let title = trash_rules::delete_question(fs::file_name(&first.name), list.len());
            self.modal = Modal::ConfirmDelete(paths, title, String::from("This cannot be undone."));
        }
    }

    /// Move what is selected now to the Trash. It asks nothing, except to offer deleting for good what
    /// cannot go there.
    fn trash_selected(&mut self) {
        if self.read_only() {
            return;
        }
        let paths: Vec<String> = self.folder.selected_entries().into_iter().map(|e| fs::join(&self.folder.dir, &e.name)).collect();
        if paths.is_empty() {
            return;
        }
        let near = self.folder.sel.cursor;
        self.trash_paths(&paths);
        if self.folder.sel.count() == 0 {
            self.select_near(near);
        }
    }

    /// Keep the selection near where it was after rows have gone.
    fn select_near(&mut self, near: Option<usize>) {
        match near.filter(|_| !self.folder.entries.is_empty()) {
            Some(i) => self.folder.sel.set(i.min(self.folder.entries.len() - 1)),
            None => self.folder.sel.clear(),
        }
    }

    /// Delete the paths a delete dialog was opened for.
    fn delete(&mut self, paths: &[String]) {
        let near = self.folder.sel.cursor;
        let mut done = 0;
        let mut error = None;
        for p in paths {
            match fs::remove_all(p) {
                Ok(()) => done += 1,
                Err(e) => {
                    error = Some(if e.is_denied() { e.explain("change", &fs::parent(p)) } else { format!("Cannot delete {}: {}", fs::file_name(p), e.message()) });
                    break;
                }
            }
        }
        self.folder.reload();
        match error {
            Some(m) => self.folder.fail(m),
            None => {
                self.select_near(near);
                self.folder.ok(if done == 1 { format!("Deleted {}", fs::file_name(&paths[0])) } else { format!("Deleted {} items", done) });
            }
        }
    }

    fn ask_rename(&mut self) {
        if self.read_only() {
            return;
        }
        if let Some(name) = self.folder.selected_entry().map(|e| e.name.clone()) {
            self.input = String::from(fs::file_name(&name));
            self.modal = Modal::Rename(name);
            self.folder.status.clear();
            self.folder.status_err = false;
        }
    }

    /// Make a new item of one of `assoc::NEW_TYPES` under a free name and rename it right away.
    fn new_item(&mut self, kind: usize) {
        if self.read_only() {
            return;
        }
        if self.folder.searching() {
            return;
        }
        let (_, stem, ext) = assoc::NEW_TYPES[kind];
        let mut n = 1;
        let name = loop {
            let name = rules::numbered_name(stem, ext, n);
            if n >= 1000 || !fs::exists(&fs::join(&self.folder.dir, &name)) {
                break name;
            }
            n += 1;
        };
        let path = fs::join(&self.folder.dir, &name);
        let made = if ext.is_empty() { fs::create_dir(&path) } else { fs::create_new(&path) };
        if let Err(e) = made {
            let message = if e.is_denied() { e.explain("change", &self.folder.dir) } else { format!("Cannot create \"{}\": {}", name, e.message()) };
            return self.folder.fail(message);
        }
        self.note_made(&path);
        self.folder.filter.clear();
        self.folder.reload();
        self.folder.select_name(&name);
        self.reveal_new = true;
        self.input = name.clone();
        self.modal = Modal::Rename(name);
        self.folder.status.clear();
        self.folder.status_err = false;
    }

    /// Put the selected items on the clipboard, to copy or to move.
    fn clip(&mut self, cut: bool) {
        if cut && self.read_only() {
            return;
        }
        let names = self.folder.selected_names();
        if names.is_empty() {
            return;
        }
        let mut text = format!("{}\n{}", CLIP_TAG, if cut { "cut" } else { "copy" });
        for n in &names {
            text.push('\n');
            text.push_str(&fs::join(&self.folder.dir, n));
        }
        if !sys::clipboard_set(&text) {
            self.folder.fail(String::from("Cannot use the clipboard: it refused the items (too many, or not allowed for this app)"));
            return;
        }
        self.cut = if cut { names.iter().map(|n| fs::join(&self.folder.dir, n)).collect() } else { Vec::new() };
        let verb = if cut { "Cut" } else { "Copied" };
        self.folder.ok(match names.as_slice() {
            [one] => format!("{} {}", verb, fs::file_name(one)),
            _ => format!("{} {} items", verb, names.len()),
        });
    }

    /// Paste the clipboard's items into this folder. Nothing is ever overwritten: an item whose name is
    /// taken gets a new name ("a (copy).txt"). Moves within the file system are renames; everything
    /// else becomes a `Job` that the frame loop carries out.
    fn paste(&mut self) {
        if self.read_only() {
            return;
        }
        if self.folder.searching() {
            return;
        }
        let text = sys::clipboard_get();
        let (cut, sources) = match clipboard_files() {
            Some(c) => c,
            None => {
                self.folder.fail(String::from("Nothing to paste: copy or cut a file first"));
                return;
            }
        };
        if cut && sources.iter().all(|s| fs::parent(s) == self.folder.dir) {
            self.folder.ok(match sources.as_slice() {
                [one] => format!("{} is already in this folder", fs::file_name(one)),
                n => format!("The {} items are already in this folder", n.len()),
            });
            return;
        }
        self.cut.clear();
        let into = &self.folder.dir;
        let started = if cut { self.transfers.paste_cut(&sources, into, text) } else { self.transfers.paste(&sources, into, false) };
        if let Err(m) = started {
            self.folder.fail(m);
        }
    }

    /// Show what the pastes that ended have changed.
    fn follow_transfers(&mut self) {
        for done in self.transfers.take_finished() {
            // pinned folders follow what was moved
            for (from, to) in done.pairs.iter().filter(|p| !fs::exists(&p.0)) {
                crate::pins::renamed(from, to);
                self.folder.moved(from, to);
            }
            if done.relocated {
                self.note_relocated();
            } else {
                self.note_pasted(&done);
            }
            if self.folder.searching() {
                if !done.moved && !done.relocated {
                    for (_, to) in &done.made {
                        self.folder.found_also(to);
                    }
                }
                self.folder.reload();
                if !done.relocated {
                    let made = done.made.iter().filter_map(|(_, to)| rules::below(&self.folder.dir, to).map(String::from));
                    let made: Vec<String> = made.collect();
                    self.folder.select_names(&made);
                }
            } else if done.into == self.folder.dir {
                self.folder.reload();
                self.folder.select_names(&done.names);
                self.folder.focus_table = true;
            } else if done.moved {
                self.folder.reload();
            }
        }
    }

    /// OK was pressed in the New Folder / New File / Rename prompt. Returns true when the prompt can close.
    fn submit_prompt(&mut self) -> bool {
        let name = String::from(self.input.trim());
        // rename what the prompt was opened for, whatever is selected now
        let old = match &self.modal {
            Modal::Rename(o) => Some(o.clone()),
            _ => None,
        };
        let old_path = old.as_ref().map(|o| fs::join(&self.folder.dir, o));
        // where the item is, which for a search result is not the folder shown
        let parent = old_path.as_ref().map_or_else(|| self.folder.dir.clone(), |p| fs::parent(p));
        if let Err(m) = rules::check_name(&parent, &name, fs::NAME_MAX, fs::PATH_MAX) {
            self.folder.fail(m);
            return false;
        }
        let path = fs::join(&parent, &name);
        if old_path.as_deref() == Some(path.as_str()) {
            return true;
        }
        if fs::exists(&path) {
            self.folder.fail(format!("\"{}\" already exists in this folder", name));
            return false;
        }
        let result = match &old_path {
            Some(from) => fs::rename(from, &path),
            None => Ok(()),
        };
        match result {
            Ok(()) => {
                let from = old_path.unwrap_or_default();
                crate::pins::renamed(&from, &path);
                self.note_renamed(&from, &path);
                let what = format!("Renamed {} to {}", fs::file_name(&from), name);
                self.folder.moved(&from, &path);
                self.folder.reload();
                self.folder.select_name(rules::below(&self.folder.dir, &path).unwrap_or(&name));
                self.folder.ok(what);
                true
            }
            Err(e) => {
                let message = if e.is_denied() {
                    e.explain("change", &parent)
                } else {
                    format!("Cannot {} \"{}\": {}", if old.is_some() { "rename to" } else { "create" }, name, e.message())
                };
                self.folder.fail(message);
                false
            }
        }
    }
}

pub fn main(args: Vec<String>) {
    let mut st = State {
        folder: Folder::new(Some((trashview::PLACE, trashview::TITLE))),
        cut: Vec::new(),
        modal: Modal::None,
        share: None,
        trash: trashview::View::new(),
        reveal_new: false,
        had_focus: true,
        watch: false,
        watch_until: None,
        looked_at: 0,
        previews: Previews::new(),
        preview: Preview::default(),
        side_is_preview: false,
        transfers: Transfers::default(),
        input: String::new(),
        drag: Default::default(),
        undo: Default::default(),
        search: Default::default(),
        strip: Default::default(),
        pins: Vec::new(),
        pins_read: None,
        missing: None,
        drives: Default::default(),
        side_keys: false,
    };
    crate::drives::watch();
    // start in the folder given on the command line
    st.folder.read_view();
    st.folder.start(&args.get(1).cloned().unwrap_or_else(|| String::from("/")));

    // the content of the design's 648 x 400 reference window
    ui::run_two("Files", 648, 374, &mut st);
}

/// The Files window, and the one of its pastes, which stays when the Files window is closed.
impl TwoWindows for State {
    fn main_window(&mut self, ui: &mut Ui) {
        self.follow_close_request(ui);
        let st = self;
        ui.min_size(480, 240 + meokit::titletabs::BAR_H); // narrower or lower, the layout does not fit
        st.follow_tabs(ui);
        // asked before the menus: the key that closes the last but one tab must not close the window too
        let one_tab = st.strip.tabs.len() < 2;
        st.menus(ui);
        // a view choice made in another window
        if settings::version() != st.folder.settings_seen && st.folder.read_view() {
            st.folder.reload();
        }
        st.follow_transfers();
        let got_focus = ui.focused && !st.had_focus;
        st.had_focus = ui.focused;
        // first: a drive that left must be known before its folder is read again
        st.follow_drives(ui, got_focus);
        // for a moment after a job went to the Archiver: a short one shows no window, so no focus comes back.
        // A longer one does, and the focus returning is enough.
        let mut watching = false;
        if let Some(until) = st.watch_until {
            watching = (until.wrapping_sub(ui.now) as i32) > 0;
            if watching {
                ui.request_frame_in(ARCHIVER_LOOK_MS);
            } else {
                st.watch_until = None;
            }
        } else if st.watch {
            st.watch = false;
            st.watch_until = Some(ui.now.wrapping_add(ARCHIVER_WATCH_MS));
            ui.request_frame_in(ARCHIVER_LOOK_MS);
        }
        if got_focus {
            st.previews.look_again(); // a file written into keeps the folder's time
        }
        // what another window did with our files shows here too: it moves them after the drag has ended
        if ui.drag_ended() == Some(ui::DragOp::Move) {
            st.watch = true;
        }
        if !ui.drag_running() {
            st.drag.dragged.clear();
        }
        if got_focus || (watching && ui.now.wrapping_sub(st.looked_at) >= ARCHIVER_LOOK_MS) {
            st.looked_at = ui.now;
            // a folder on a drive waits for the list: reading one that was pulled can hang for seconds
            if st.drive_in_doubt() {
                st.drives.refresh_due = true;
            } else {
                st.folder.refresh();
            }
        }
        // another window or program may have changed the Trash while this one was in the background
        if got_focus && st.folder.in_place() {
            st.folder.reload();
        }
        let in_trash = st.folder.in_place();
        // keys that work wherever the focus is (the table has its own: Enter, Delete, Backspace,
        // Ctrl+C / X / V / A, Alt+Left / Right / Up)
        if !ui.modal_open() {
            // with tabs it is "Close tab" in the File menu
            if ui.ctrl_key('w') && one_tab {
                ui.request_close();
            }
            if let Some(k) = ui.key_pressed().filter(|k| k.mods & MOD_CTRL != 0 && (k.code == key::PGDN || k.code == key::PGUP)) {
                st.step_tab(ui, k.code == key::PGDN);
            }
            if ui.ctrl_key('n') && !in_trash && !st.folder.gone {
                st.new_item(0);
            }
            // F2 is the key the menu shows; Ctrl+E does the same
            let f2 = matches!(ui.key_pressed(), Some(k) if k.code == key::F1 + 1 && k.plain());
            // on a drive Leader+E ejects ("Eject" in the File menu)
            let ejects = st.current_drive().is_some() && ui.key_pressed().is_some_and(|k| k.mods & MOD_LEADER != 0);
            if (f2 || ui.ctrl_key('e') && !ejects) && !in_trash {
                st.ask_rename();
            }
            if matches!(ui.key_pressed(), Some(k) if k.code == key::HOME && k.mods & MOD_ALT != 0) {
                st.folder.home();
            }
            if ui.ctrl_key('z') && !ui.text_focused() && !matches!(st.modal, Modal::Rename(_)) {
                let shift = ui.key_pressed().is_some_and(|k| k.mods & MOD_SHIFT != 0);
                st.step_history(if shift { Way::Redo } else { Way::Undo });
            }
            if ui.ctrl_key('d') && !in_trash && !ui.text_focused() && !matches!(st.modal, Modal::Rename(_)) {
                st.duplicate();
            }
            if ui.ctrl_key('i') && !in_trash {
                // on the drive when its row has the keys, else on what is selected
                match st.current_drive().and_then(|d| d.at.clone()).filter(|_| st.side_keys) {
                    Some(at) => st.info_of_drive(&at),
                    None => st.show_info(),
                }
            }
            if ui.ctrl_key('l') {
                st.folder.focus_path = true;
            }
            if ui.ctrl_key('r') {
                st.refresh_now();
            }
        }

        let escape = st.escape_ends_search(ui);
        let unfiltered = st.folder.filter.is_empty();

        // toolbar: back, forward, up; the path (type a path and press Enter); search
        ui.edge_to_edge();
        ui.toolbar(|ui| {
            // the views' two buttons, and in the Trash its two actions
            let tail = if st.folder.in_place() {
                2 * theme::ICON_BTN_W + ui.button_width("Restore") + ui.button_width("Empty Trash") + 5 * theme::ROW_GAP
            } else {
                2 * theme::ICON_BTN_W + 3 * theme::ROW_GAP
            };
            if st.folder.nav_bar(ui, tail, Some(theme::SEARCH_W)) {
                if st.folder.in_place() {
                    st.sync_trash();
                    st.trash.search(&st.folder.filter);
                } else {
                    st.search_changed(ui, unfiltered);
                }
            }
            st.folder.view_buttons(ui);
            // the Trash has two actions after the views' buttons
            if st.folder.in_place() {
                st.sync_trash();
                if st.trash.toolbar(ui, &st.folder.home) {
                    // emptying takes everything, so nothing stays hidden by a search
                    st.folder.filter.clear();
                    st.trash.search(&st.folder.filter);
                }
            }
        });

        st.follow_search(ui);
        ui.reserve_bottom(theme::STATUS_BAR_H);
        st.previews.begin(&st.folder.dir, st.folder.read);
        // sidebar (Places, pinned folders, Devices) and the table, side by side
        st.read_pins(got_focus);
        let sidebar = st.folder.sidebar_rows(&[(trashview::TITLE, theme::blue(), Icon::Bin, trashview::PLACE)], &st.pins, &st.drives.list);
        let marks = st.drive_marks(&sidebar, sidebar.missing.len());
        let mut eject_row = None;
        let mut side_keys = false;
        // the page of a folder that is not there stays until the view goes elsewhere
        st.missing.take_if(|m| m.1 != st.folder.read);
        let gone = st.missing.as_ref().map(|m| m.0.clone());
        let mut place = gone.as_ref().and_then(|g| sidebar.pins.clone().find(|&i| sidebar.targets[i] == *g)).unwrap_or(sidebar.here);
        let mut place_chosen = false;
        let mut side_drag = None;
        let mut side_menu = None;
        let mut side_middle = None;
        // faded: the folders that are not there, and the pinned row that is being dragged
        let dragged = if ui.drag_running() { st.drag.pin.as_deref() } else { None };
        let faded_rows: Vec<bool> = (0..sidebar.missing.len())
            .map(|i| sidebar.missing[i] || sidebar.pins.contains(&i) && dragged == Some(sidebar.targets[i].as_str()))
            .collect();
        ui.columns(
            // the drawn sidebar is FILES_SIDEBAR_W and then its divider
            theme::FILES_SIDEBAR_W + theme::BORDER,
            |ui| {
                ui.drag_source();
                ui.drop_rows(drag::SIDE, ui::DropKinds::Both);
                ui.dim_rows(&faded_rows);
                ui.sidebar_marks(&marks);
                place_chosen = ui.sidebar_tiles(&sidebar.tiles(), &mut place);
                side_drag = ui.drag_started();
                side_middle = ui.sidebar_middle();
                side_menu = ui.sidebar_menu().map(|i| (ui.mouse.0, ui.mouse.1, i));
                eject_row = ui.sidebar_mark_chosen();
                side_keys = ui.sidebar_focused();
            },
            |ui| {
                if st.folder.focus_table {
                    st.folder.focus_table = false;
                    ui.autofocus();
                }
                if st.folder.in_place() {
                    let look = trashview::Look { view: st.folder.view, icon_size: st.folder.icon_size, show_extensions: st.folder.show_extensions };
                    st.sync_trash();
                    // what the view does not use itself: the keys that leave it
                    if let Some(k) = st.trash.show(ui, &look) {
                        let alt = k.mods & MOD_ALT != 0;
                        match k.code {
                            key::BACKSPACE => st.folder.back(),
                            key::LEFT if alt => st.folder.back(),
                            key::RIGHT if alt => st.folder.forward(),
                            _ => {}
                        }
                    }
                    st.follow_trash_view(ui);
                    return;
                }
                if let Some(path) = gone.as_deref() {
                    st.missing_page(ui, path, true);
                    return;
                }
                if st.folder.gone {
                    let path = st.folder.dir.clone();
                    st.missing_page(ui, &path, false);
                    return;
                }
                let faded: Vec<bool> = st
                    .folder
                    .entries
                    .iter()
                    .map(|e| {
                        let path = fs::join(&st.folder.dir, &e.name);
                        rules::is_hidden(fs::file_name(&e.name)) || st.cut.contains(&path) || st.drag.dragged.contains(&path)
                    })
                    .collect();
                // the icon view, and an empty folder in either view; otherwise the list
                st.declare_items(ui);
                let ev = if st.folder.shows_icons() { st.icon_view(ui, &faded) } else { st.folder.list(ui, &faded) };
                st.follow_items(ui);
                if let Some(e) = ui.row_middle().and_then(|i| st.folder.entries.get(i)).filter(|e| e.is_dir) {
                    let path = fs::join(&st.folder.dir, &e.name);
                    st.open_in_tab(ui, &path);
                }
                // Space previews, unless it belongs to a name being typed or renamed
                if matches!(ev, TableEvent::Char(' ')) && !st.folder.typing(ui.now) && !matches!(st.modal, Modal::Rename(_)) {
                    st.toggle_preview();
                    return;
                }
                // Escape closes the preview before it does anything to the selection
                if matches!(ev, TableEvent::Key(k) if k.code == key::ESC) && st.preview.is_open() {
                    st.preview.close();
                    return;
                }
                match st.folder.handle(ev, ui.now) {
                    TableEvent::Open(_) => st.open_selected(),
                    TableEvent::Menu(row) => st.modal = Modal::Menu(ui.mouse.0, ui.mouse.1, row.is_some()),
                    TableEvent::Key(k) => {
                        let ctrl = k.mods & MOD_CTRL != 0;
                        match k.code {
                            key::DELETE if k.mods & MOD_SHIFT != 0 => st.ask_delete(),
                            key::DELETE => st.trash_selected(),
                            c if ctrl && c == 'c' as u32 => st.clip(false),
                            c if ctrl && c == 'x' as u32 => st.clip(true),
                            c if ctrl && c == 'v' as u32 => st.paste(),
                            _ => {}
                        }
                    }
                    _ => {}
                }
            },
        );
        st.follow_sidebar(ui, &sidebar, side_drag);
        st.side_keys = side_keys;
        // a middle click on a folder's row opens it in a tab behind
        if let Some(i) = side_middle {
            let target = sidebar.targets.get(i).map_or("", |t| t.as_str());
            if !target.is_empty() && target != trashview::PLACE && sidebar.missing.get(i) != Some(&true) {
                let target = String::from(target);
                st.open_in_tab(ui, &target);
            }
        }
        let drive_at = |row: usize| sidebar.drives.iter().find(|d| d.0 == row).map(|d| d.1);
        if let Some((x, y, i)) = side_menu {
            if sidebar.pins.contains(&i) {
                st.modal = Modal::PinMenu(x, y, sidebar.targets[i].clone());
                ui.request_frame();
            } else if let Some(key) = drive_at(i) {
                st.modal = Modal::DriveMenu(x, y, key);
                ui.request_frame();
            }
        }
        if let Some(key) = eject_row.and_then(drive_at) {
            st.eject(ui, key.0);
        }
        if let Some(key) = place_chosen.then(|| drive_at(place)).flatten() {
            st.open_drive(ui, key);
        } else if place_chosen {
            if sidebar.missing.get(place) == Some(&true) {
                st.missing = Some((sidebar.targets[place].clone(), st.folder.read));
                st.folder.path_field = sidebar.targets[place].clone();
                ui.request_frame();
            } else {
                st.missing = None;
                st.folder.choose(&sidebar, place);
            }
        }

        if escape {
            st.end_search(ui);
        }

        // status bar: a message if there is one, otherwise the counts; free space at the right
        let left = if !st.folder.status.is_empty() { st.folder.status.clone() } else { st.counts() };
        if st.folder.in_place() {
            st.sync_trash();
        }
        // a message from before (of a folder, or "Refreshed") does not hide what the Trash says now
        if st.trash.take_acted() {
            st.folder.status.clear();
            st.folder.status_err = false;
            ui.request_frame();
        }
        if st.missing.is_some() || st.folder.gone && !st.folder.in_place() {
            ui.status_bar_parts("", "", false);
        } else if st.folder.in_place() && st.folder.status.is_empty() {
            let (left, right, error) = st.trash.status();
            ui.status_bar_parts(&left, &right, error);
        } else {
            let right = match (st.read_only(), st.folder.free_text.as_str()) {
                (false, free) => String::from(free),
                (true, "") => String::from("Read only"),
                (true, free) => format!("Read only, {}", free),
            };
            ui.status_bar_parts(&left, &right, st.folder.status_err);
        }

        // thumbnails of what was drawn (the list view draws none, so it starts no helper) and the preview
        if st.folder.in_place() {
            st.preview.close();
        }
        st.preview.update(&mut st.previews, &st.folder);
        st.previews.work(ui);
        // the preview window opens, closes and redraws in the next round: without this an idle program would
        // wait for the next input first
        if st.preview.changed() {
            ui.request_frame();
        }

        // modal dialogs come last
        if core::mem::take(&mut st.reveal_new) {
            ui.reveal_selection();
            ui.request_frame();
        }
        if st.folder.in_place() && st.modal == Modal::None && st.trash.dialogs(ui, &st.folder.home) {
            st.folder.focus_table = true;
            ui.request_frame();
        }
        if let Some(mut d) = st.share.take() {
            if d.draw(ui) {
                st.share = Some(d);
            } else {
                st.folder.focus_table = true;
            }
        }
        let restored = st.trash.take_restored();
        if !restored.is_empty() {
            st.note_restored(restored);
            ui.request_frame(); // the Edit menu was drawn without this step
        }
        if st.modal == Modal::None {
            st.drive_notice(ui);
        }
        match st.modal.clone() {
            Modal::None => {}
            Modal::DriveMenu(x, y, key) => st.drive_menu(ui, x, y, key),
            // the icon view renames in the cell
            Modal::Rename(_) if st.folder.view == VIEW_ICONS => {}
            Modal::Rename(_) => {
                let (title, ok) = ("Rename", "Rename");
                let msg = if st.folder.status_err { st.folder.status.clone() } else { String::new() };
                match ui.prompt(title, &msg, &mut st.input, ok) {
                    Some(true) => {
                        if st.submit_prompt() {
                            st.modal = Modal::None;
                            st.folder.focus_table = true;
                        }
                    }
                    Some(false) => {
                        st.modal = Modal::None;
                        st.folder.focus_table = true;
                        if st.folder.status_err {
                            st.folder.status.clear();
                            st.folder.status_err = false;
                        }
                    }
                    None => {}
                }
            }
            Modal::ConfirmDelete(paths, title, msg) => match ui.dialog_danger(&title, &msg, &["Cancel", "Delete"]) {
                Some(1) => {
                    st.delete(&paths);
                    st.modal = Modal::None;
                    st.folder.focus_table = true;
                }
                Some(_) => {
                    st.modal = Modal::None;
                    st.folder.focus_table = true;
                }
                None => {}
            },
            Modal::PinMenu(x, y, path) => {
                if let Some(choice) = ui.popup_menu(x, y, &["Open", "Unpin"]) {
                    st.modal = Modal::None;
                    st.folder.focus_table = true;
                    match choice {
                        Some(0) if fs::stat(&path).is_ok_and(|s| s.1) => st.folder.navigate(&path),
                        Some(1) => st.toggle_pin(&path),
                        _ => {}
                    }
                    ui.request_frame();
                }
            }
            Modal::Menu(x, y, on_row) => st.context_menu(ui, x, y, on_row),
        }
    }

    fn side_wanted(&mut self) -> Option<(&'static str, i32, i32)> {
        // one second window: a paste that needs it takes it from the preview
        let transfers = self.transfers.window();
        if transfers.is_some() {
            self.preview.close();
        }
        self.side_is_preview = transfers.is_none();
        self.preview.seen();
        transfers.or_else(|| self.preview.window())
    }

    fn side_is_question(&self) -> bool {
        // the preview has no cell of its own in the bar and goes where Files goes
        self.side_is_preview || self.transfers.question()
    }

    fn side_window(&mut self, ui: &mut Ui) {
        if !self.side_is_preview {
            return self.transfers.draw(ui);
        }
        match self.preview.draw(ui) {
            preview::Action::None => {}
            preview::Action::Close => self.preview.close(),
            preview::Action::Step(by) => self.step_preview(by),
            preview::Action::Play => self.open_selected(),
        }
    }

    fn title_tabs(&self) -> bool {
        true
    }

    fn main_closed(&mut self) {
        self.search.stop();
        self.preview.close();
    }

    fn work(&mut self) -> bool {
        self.transfers.work()
    }
}
