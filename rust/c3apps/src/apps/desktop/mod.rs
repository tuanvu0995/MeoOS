//! The desktop: one window at the bottom level showing the files of `<home>/Desktop`, and Trash, as icons the
//! user places (docs/ui/desktop.md). The session starts it and starts it again when it ends.
//!
//! This file is the program and what the user does to it; `items.rs` reads the folder and keeps the places,
//! `actions.rs` does things with files, `drag.rs` is drag and drop, `windows.rs` runs the windows, `menus.rs`
//! has the menus and `dialogs.rs` the question windows.
//! Cells, saved positions and file formats are in `crate::desktop`, which needs no screen.

mod actions;
mod dialogs;
mod drag;
mod items;
mod menus;
mod new_shortcut;
mod shortcuts;
mod windows;

use crate::desktop::grid::{Cell, Grid, IconSize, Insets};
use crate::desktop::shortcut::Target;
use crate::desktop::{Backdrop, Choice};
use crate::transfers::Transfers;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::grid_layout::GridSize;
use meokit::ui::{
    self, key, theme, CloseReason, GridItem, GridOptions, Selection, TableEvent, Ui, FILL, MOD_CTRL, MOD_SHIFT,
};
use meokit::{appicon, sandbox, settings, sys, theme_tokens, win};

use items::{Item, Kind};

/// The setting "Icon size": 0 small, 1 normal, 2 large.
const KEY_ICON_SIZE: &str = "desktop.icon_size";
const KEY_SHOW_ICONS: &str = "desktop.show_icons";
/// The order last chosen with "Sort by": 0 name, 1 type, 2 size.
const KEY_SORT: &str = "desktop.sort";
/// How often the folder is read again: there is no notice when a file changes.
const RESCAN_MS: u32 = 2000;
/// A question that leaves the screen as it is opens after this long.
const ASK_AFTER_MS: u32 = 300;
const F2: u32 = key::F1 + 1;
const F5: u32 = key::F1 + 4;

struct Desk {
    /// `<home>/Desktop`, the home folder, and the file the icon places are saved in.
    dir: String,
    home: String,
    places_file: String,
    /// Everything on the desktop, in the order new icons take free cells.
    items: Vec<Item>,
    places: items::Places,
    /// What the grid shows: index into `items` and the cell, for the items that have one.
    shown: Vec<(usize, Cell)>,
    /// Indexes into `shown`.
    sel: Selection,
    size: IconSize,
    show_icons: bool,
    /// The part of the window below the top bar: everything but the picture stays in it.
    screen: (i32, i32),
    /// The rows of the window that lie under the top bar.
    bar: i32,
    /// What the dock covers of the window.
    insets: Insets,
    scanned_at: u32,
    settings_seen: u32,
    menu: Option<menus::Context>,
    /// The item being renamed (index into `shown`) and the new name.
    rename: Option<(usize, String)>,
    drag: drag::Drag,
    /// The copies and moves of files dropped here; their window is `windows.rs`'s.
    transfers: Transfers,
    /// A question to ask in its own window.
    ask: Option<dialogs::Ask>,
    /// When `ask` was first seen: the frames shown by then, and the time.
    ask_seen: Option<(u32, u32)>,
    paste: Option<actions::Paste>,
    /// The paths on the clipboard that are cut: their icons are faded.
    cut: Vec<String>,
    wallpaper: Wallpaper,
}

/// The picture behind the icons, placed for the theme it was last read in.
struct Wallpaper {
    backdrop: Option<Backdrop>,
    colour: u32,
    /// Another number whenever the picture changes (`Surface::paint`).
    version: u32,
    seen: Option<(Choice, bool)>,
}

/// What a dock that stays on the screen covers of the desktop (docs/ui/dock.md): its thickness, on its edge.
fn dock_insets() -> Insets {
    if settings::get_int("dock.hide", 1) == 2 {
        return Insets::default();
    }
    let thickness = if settings::get_int("dock.size", 1) == 0 { 25 } else { 41 };
    let mut i = Insets::default();
    match settings::get_int("dock.edge", 1) {
        0 => i.left = thickness,
        2 => i.right = thickness,
        _ => i.bottom = thickness,
    }
    i
}

impl Desk {
    fn new(home: String, screen: (i32, i32), bar: i32) -> Desk {
        let mut d = Desk {
            dir: meokit::fs::join(&home, "Desktop"),
            places_file: meokit::fs::join(&home, ".desktop-positions"),
            home,
            items: Vec::new(),
            places: items::Places::default(),
            shown: Vec::new(),
            sel: Selection::new(),
            size: IconSize::Small,
            show_icons: true,
            screen,
            bar,
            insets: Insets::default(),
            scanned_at: 0,
            settings_seen: 0,
            menu: None,
            rename: None,
            drag: drag::Drag::default(),
            transfers: Transfers::default(),
            ask: None,
            ask_seen: None,
            paste: None,
            cut: Vec::new(),
            wallpaper: Wallpaper { backdrop: None, colour: 0, version: 0, seen: None },
        };
        d.places.load(&d.places_file);
        d.read_settings();
        d.rescan();
        d
    }

    fn read_settings(&mut self) {
        self.settings_seen = settings::version();
        let size = IconSize::from_setting(settings::get_int(KEY_ICON_SIZE, 0));
        let show = settings::get_bool(KEY_SHOW_ICONS, true);
        let insets = dock_insets();
        if (size, show, insets) != (self.size, self.show_icons, self.insets) {
            (self.size, self.show_icons, self.insets) = (size, show, insets);
            self.arrange();
        }
    }

    /// The screen's logical size changes with the interface size (docs/graphics/ui-scale.md), and the window with it:
    /// the icons stand on the new grid and the picture is placed again.
    fn follow_screen(&mut self) {
        let (sw, sh) = win::screen_size();
        let screen = (sw, sh - self.bar);
        if screen != self.screen {
            self.screen = screen;
            self.wallpaper.seen = None;
            self.arrange();
        }
    }

    fn read_wallpaper(&mut self) {
        let choice = Choice::read();
        let seen = Some((choice, settings::get_bool("ui.dark", false)));
        let w = &mut self.wallpaper;
        if seen != w.seen {
            w.seen = seen;
            w.version = w.version.wrapping_add(1);
            w.colour = theme::desktop();
            // the picture is placed on the whole screen, which the window covers: the bar lies over its top
            // before the new one is made: two pictures of the screen's size are not needed at once
            w.backdrop = None;
            w.backdrop = choice.backdrop(win::screen_size());
        }
    }

    fn draw_wallpaper(&self, ui: &mut Ui) {
        let (w, h) = (self.screen.0, self.screen.1 + self.bar);
        // a window that starts below the bar shows the picture from there
        let top = win::screen_size().1 - h;
        let wallpaper = &self.wallpaper;
        match &wallpaper.backdrop {
            Some(b) => {
                let colour = wallpaper.colour & 0x00FF_FFFF;
                ui.canvas().paint(0, 0, w, h, wallpaper.version, |y, x, row| b.row(y + top, x, row, colour))
            }
            None => ui.canvas().fill(0, 0, w, h, wallpaper.colour),
        }
    }

    fn grid(&self) -> Grid {
        Grid::within(self.screen.0, self.screen.1, &self.size.metrics(), self.insets)
    }

    fn widget_size(&self) -> GridSize {
        match self.size {
            IconSize::Small => GridSize::Small,
            IconSize::Normal => GridSize::Normal,
            IconSize::Large => GridSize::Large,
        }
    }

    /// The clipboard is only readable while the desktop has the focus; without it nothing is shown as cut.
    fn read_cut(&mut self) {
        self.cut = match crate::apps::explorer::clipboard_files() {
            Some((true, paths)) => paths,
            _ => Vec::new(),
        };
    }

    /// Read the folder again. The selection and a rename stay with their files.
    fn rescan(&mut self) {
        self.read_cut();
        self.scanned_at = sys::now_ms();
        let found = items::read(&self.dir);
        if found != self.items {
            self.change_items(|d| d.items = found);
        }
    }

    /// Give every item its cell again (the items, the size or the places changed).
    fn arrange(&mut self) {
        self.change_items(|_| {});
    }

    fn change_items(&mut self, change: impl FnOnce(&mut Desk)) {
        let selected: Vec<String> = self.selected().iter().map(|i| i.key.clone()).collect();
        let renaming = self.rename.as_ref().and_then(|(i, _)| self.item(*i)).map(|i| i.key.clone());
        change(self);
        let grid = self.grid();
        self.shown = if self.show_icons { self.places.arrange(&self.items, &grid, &self.places_file) } else { Vec::new() };
        self.sel.clear();
        for key in &selected {
            if let Some(i) = self.find(key) {
                self.sel.add(i);
                self.sel.cursor = Some(i);
                self.sel.anchor = Some(i);
            }
        }
        match renaming.and_then(|k| self.find(&k)) {
            Some(i) => {
                if let Some(r) = self.rename.as_mut() {
                    r.0 = i;
                }
            }
            None => self.rename = None,
        }
        self.drag.on = None;
    }

    fn item(&self, shown: usize) -> Option<&Item> {
        self.shown.get(shown).and_then(|&(i, _)| self.items.get(i))
    }

    /// Where in `shown` the item with this key is.
    fn find(&self, key: &str) -> Option<usize> {
        self.shown.iter().position(|&(i, _)| self.items[i].key == key)
    }

    fn selected(&self) -> Vec<&Item> {
        self.sel.indices().into_iter().filter_map(|i| self.item(i)).collect()
    }

    /// The top left corner of every shown cell.
    fn positions(&self) -> Vec<(i32, i32)> {
        let grid = self.grid();
        self.shown
            .iter()
            .map(|&(_, cell)| {
                let r = grid.rect(cell);
                (r.x, r.y)
            })
            .collect()
    }

    /// The icon under a point, by the same cells the grid draws.
    fn hit(&self, x: i32, y: i32) -> Option<usize> {
        let grid = self.grid();
        let size = self.widget_size();
        self.shown.iter().position(|&(i, cell)| {
            let r = grid.rect(cell);
            let h = size.cell_h(size.lines(&self.items[i].label));
            x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + h
        })
    }

    /// The icons `moved` (indexes into `shown`) were dragged by (dx, dy) on the desktop.
    fn drop_icons(&mut self, moved: &[usize], dx: i32, dy: i32) {
        let m = self.size.metrics();
        // to the nearest whole number of cells
        let by = ((dx + dx.signum() * (m.cell_w / 2)) / m.cell_w, (dy + dy.signum() * (m.cell_h / 2)) / m.cell_h);
        if by != (0, 0) {
            let grid = self.grid();
            self.places.drop_items(&self.items, &self.shown, moved, by, &grid, &self.places_file);
        }
        self.arrange();
    }

    fn select_new(&mut self, name: &str) {
        self.rescan();
        if let Some(i) = self.find(name) {
            self.sel.set(i);
        }
    }

    fn start_rename(&mut self) {
        let [i] = self.sel.indices()[..] else { return };
        if let Some(item) = self.item(i).filter(|it| it.kind != Kind::Trash) {
            let name = if item.target.is_some() { &item.label } else { &item.name };
            self.rename = Some((i, name.clone()));
        }
    }

    /// While files are copied, signing out and shutting down wait (docs/ui/lifecycle.md). This window stays until
    /// the paste's own window is there to hold them, then goes.
    fn follow_close_request(&mut self, ui: &mut Ui) {
        ui.intercept_close(self.transfers.under_way().is_some());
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

    fn frame(&mut self, ui: &mut Ui) {
        // Questions have windows of their own, which run until they are answered. A frame goes to the screen
        // first, so that the menu the question came from is gone; one that came from a key changes nothing to
        // show, and opens after a moment.
        if self.ask.is_some() {
            let (shown, since) = *self.ask_seen.get_or_insert((ui.frames_shown(), ui.now));
            if ui.frames_shown() != shown || ui.now.wrapping_sub(since) >= ASK_AFTER_MS {
                self.ask_seen = None;
                if let Some(ask) = self.ask.take() {
                    dialogs::run(self, ui, ask);
                }
            }
        }
        self.follow_screen();
        if settings::version() != self.settings_seen {
            self.read_settings();
        }
        let due = sys::now_ms().wrapping_sub(self.scanned_at);
        if due >= RESCAN_MS && !ui.drag_running() && self.paste.is_none() {
            drag::land(self);
            self.rescan();
        }
        let rescan_in = RESCAN_MS.saturating_sub(sys::now_ms().wrapping_sub(self.scanned_at)).max(1);
        ui.request_frame_in(if self.ask.is_some() { ASK_AFTER_MS } else { rescan_in });

        // the window is the screen and changes in small places
        ui.redraw_changed_only();
        self.follow_close_request(ui);
        menus::bar(self, ui);
        ui.edge_to_edge();
        // here, where the theme the colours come from is up to date
        self.read_wallpaper();
        self.draw_wallpaper(ui);
        // the grid starts at the bar's lower edge
        ui.spacer(self.bar);

        self.drag.follow_pointer(ui.pointer());
        let positions = self.positions();
        let items: Vec<GridItem> = self
            .shown
            .iter()
            .map(|&(i, _)| {
                let item = &self.items[i];
                let cut = item.kind != Kind::Trash && self.cut.iter().any(|p| *p == meokit::fs::join(&self.dir, &item.name));
                let dim = cut || (ui.drag_running() && self.drag.takes(&item.key));
                GridItem { name: &item.label, icon: item.icon, dim }
            })
            .collect();
        let shortcut: Vec<bool> = self.shown.iter().map(|&(i, _)| self.items[i].target.is_some()).collect();
        // the icon of the app a shortcut opens: (command, id, name)
        let installed = if self.shown.iter().any(|&(i, _)| matches!(self.items[i].target, Some(Target::App(_)))) {
            shortcuts::apps()
        } else {
            Vec::new()
        };
        let app_of: Vec<Option<&sandbox::AppInfo>> = self
            .shown
            .iter()
            .map(|&(i, _)| match &self.items[i].target {
                Some(Target::App(id)) => installed.iter().find(|a| a.id == *id),
                _ => None,
            })
            .collect();
        let size = self.widget_size();
        let mut tile = |s: &mut meokit::gfx::Surface, i: usize, r: ui::Rect, _: meokit::gfx::Color| {
            if let Some(Some(app)) = app_of.get(i) {
                appicon::draw(s, r.x, r.y, r.w, appicon::builtin(&app.cmd), &app.id, &app.name);
                return true;
            }
            false
        };
        let mut opts = GridOptions::new(size);
        opts.positions = Some(&positions);
        opts.background = false;
        opts.plates = true;
        opts.badges = &shortcut;
        opts.drop_target = self.drag.on;
        opts.picture = Some(&mut tile);
        let mut new_name = self.rename.clone();
        opts.rename = new_name.as_mut().map(|(i, s)| (*i, s));
        // the grid has the keyboard; not while a name is typed: a field that takes the focus selects all of it
        if self.rename.is_none() {
            ui.autofocus();
            ui.drag_source();
        }
        let response = ui.icon_grid(&items, &mut self.sel, opts, FILL);
        drop(items);
        if self.rename.is_none() {
            drag::follow(self, ui);
        }

        if self.rename.is_some() {
            self.rename = new_name;
            let escaped = matches!(ui.key_pressed(), Some(k) if k.code == key::ESC);
            if response.renamed {
                actions::rename(self);
                ui.request_frame();
            } else if escaped || matches!(response.event, TableEvent::Select(_) | TableEvent::Menu(_) | TableEvent::Open(_)) {
                self.rename = None;
                ui.request_frame();
            }
        } else {
            self.event(ui, response.event);
        }
        menus::context(self, ui);
        actions::carry_on(self, ui);
    }

    fn event(&mut self, ui: &mut Ui, event: TableEvent) {
        match event {
            TableEvent::Open(i) => actions::open(self, i),
            TableEvent::Menu(on) => {
                let (x, y, _) = ui.pointer();
                self.menu = Some(menus::Context { x, y, on_item: on.is_some() });
                ui.request_frame();
            }
            TableEvent::Key(k) => {
                let ctrl = k.mods & MOD_CTRL != 0;
                match k.code {
                    key::DELETE if k.mods & MOD_SHIFT != 0 => actions::ask_delete(self),
                    key::DELETE => actions::to_trash(self),
                    F2 => self.start_rename(),
                    F5 => self.rescan(),
                    c if ctrl && c == 'c' as u32 => actions::clip(self, false),
                    c if ctrl && c == 'x' as u32 => actions::clip(self, true),
                    c if ctrl && c == 'v' as u32 => actions::paste(self),
                    c if ctrl && k.mods & MOD_SHIFT != 0 && c == 'n' as u32 => actions::new_item(self, actions::New::Folder),
                    _ => return,
                }
                ui.request_frame();
            }
            _ => {}
        }
    }
}

pub fn main(_args: Vec<String>) {
    let home = sandbox::home_dir();
    if home.is_empty() {
        sys::print("desktop: no home folder\n");
        return;
    }
    let (sw, sh) = win::screen_size();
    // the display server gives this window the whole screen, whatever size is asked for
    let opts = win::Opts { title: "Desktop", pos: None, size: (sw, sh), flags: win::BOTTOM };
    let Some(id) = win::create(&opts) else {
        sys::print("desktop: cannot create the desktop window (is one there already?)\n");
        return;
    };
    let Some(r) = win::rect(id) else { return };
    let bar = theme_tokens::BAR_H - r.y;
    let desk = Desk::new(home, (r.w, r.h - bar), bar);
    // programs started from the desktop begin in its folder
    let _ = meokit::fs::change_dir(&desk.dir);
    windows::run(id, desk);
}
