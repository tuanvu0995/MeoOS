//! The Music app (docs/apps/music.md): the window, and the player that goes on when the window is closed.
//!
//! | Module | For |
//! |---|---|
//! | `engine`, `source` | decoding into the sound stream |
//! | `playback` | the queue, the session, counting plays |
//! | `catalog` | the library on disk, the scan, playlists, favourites |
//! | `view` | the page, its history and its lists |
//! | `chrome`, `pages`, `tracks`, `queue_panel`, `draw` | the window |
//! | `actions` | what the user asked for, context menus, dialogs |
//! | `instance` | one player per user |
#![no_std]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;

use musiccore::library::SongId;
use meokit::fs;
use meokit::media::Button;
use meokit::sys;
use meokit::ui::{self, theme, Ui};

pub mod actions;
pub mod catalog;
pub mod chrome;
pub mod covers;
pub mod draw;
pub mod engine;
pub mod instance;
pub mod menus;
pub mod now_playing;
pub mod pages;
pub mod playback;
pub mod queue_panel;
pub mod source;
pub mod tracks;
pub mod view;

use actions::{Action, Dialog, Menu};
use draw::rect;
use view::{Page, View};

/// The window as the design draws it, with its title bar and frame line.
const WINDOW_W: i32 = 880;
const WINDOW_H: i32 = 534;
const SIDEBAR_W: i32 = 152;
/// Where the pages start, under the toolbar and its line.
const BODY_Y: i32 = 29;
/// The player bar with the line above it.
const BAR_H: i32 = 53;

/// Where the line above the player bar is: from the bottom, because a small screen makes the window lower than
/// it asked to be.
fn bar_y(ui: &Ui) -> i32 {
    ui.h - BAR_H
}
const QUEUE_W: i32 = 209;

pub struct App {
    catalog: catalog::Catalog,
    playback: playback::Playback,
    view: View,
    queue_open: bool,
    menu: Option<(Menu, (i32, i32))>,
    dialog: Option<Dialog>,
    /// The place the knob of the seek bar is dragged to.
    seeking: Option<u32>,
    /// Counts changes of favourites and play counts, which the lists are made from.
    history_changes: u32,
    instance: instance::Instance,
    /// The window closes to open again, in front.
    reopen: bool,
    /// The window closed because the system logs out, shuts down or restarts.
    ending: bool,
    covers: covers::Covers,
    /// The entry in Quick controls and on the lock screen.
    now_playing: now_playing::NowPlaying,
}

impl App {
    /// Plays the file at the absolute `path`, as `music <path>` asks: the queue becomes this one song. A file that
    /// cannot be played changes nothing.
    fn open(&mut self, path: &str) {
        // as the library writes paths, without "." and ".."
        let path = musiccore::path::resolve("/", path);
        if let Some(id) = self.catalog.song_at(&path) {
            self.playback.play_list(&self.catalog, &[id], Some(0));
            self.now_playing.forget();
        }
    }

    /// Whether the window has the sidebar and the player: there are songs, or one from outside the library is
    /// loaded.
    pub(crate) fn has_player(&self) -> bool {
        !self.catalog.songs().is_empty() || self.catalog.scanning() || self.playback.current().is_some()
    }

    /// Carries out what Quick controls, the lock screen and the media keys sent.
    fn commands(&mut self) {
        while let Some(button) = self.now_playing.take(0) {
            self.command(button);
        }
    }

    fn command(&mut self, button: Button) {
        match button {
            Button::PlayPause => self.playback.toggle(&self.catalog),
            Button::Next => self.playback.next(&self.catalog),
            Button::Previous => self.playback.previous(&self.catalog),
        }
    }

    /// The work that goes on without input: the scan and the sound. Returns when it wants to run again.
    fn work(&mut self) -> Option<u32> {
        let mut wait = None;
        if self.catalog.scanning() {
            if let Some(paths) = self.catalog.scan_step() {
                self.playback.renew(&paths, &self.catalog);
            }
            wait = Some(1);
        }
        let played = self.playback.current();
        if let Some(next) = self.playback.pump(&mut self.catalog) {
            wait = Some(wait.map_or(next, |w: u32| w.min(next)));
        }
        if self.playback.current() != played {
            self.history_changes += 1;
        }
        self.commands();
        now_playing::update(self);
        wait
    }
}

impl App {
    /// The picture of the album of `songs` in the square `r`, or the tile of an album without one.
    pub(crate) fn cover(&self, ui: &mut Ui, r: ui::Rect, songs: &[SongId], behind: u32) {
        self.cover_corners(ui, r, songs, behind, draw::corner::ALL);
    }

    /// `cover` with only these corners rounded: a tile of a picture made of several.
    pub(crate) fn cover_corners(&self, ui: &mut Ui, r: ui::Rect, songs: &[SongId], behind: u32, corners: u8) {
        let lib = self.catalog.songs();
        let album = songs.first().map_or("", |&id| lib.text(lib.song(id).album));
        let source = songs.iter().copied().find(|&id| lib.song(id).cover != 0).map(|id| {
            let song = lib.song(id);
            covers::Source { path: lib.path(id), size: song.stamp.size, cover: song.cover }
        });
        if !source.is_some_and(|s| self.covers.draw(ui, r, &s, behind, corners)) {
            draw::cover(ui, r, draw::hue(album), corners);
        }
    }
}

fn keys(app: &mut App, ui: &mut Ui, out: &mut Vec<Action>) {
    if ui.modal_open() || ui.has_focus() {
        return;
    }
    if ui.char_typed() == Some(' ') {
        out.push(Action::Toggle);
    }
    let Some(key) = ui.key_pressed() else { return };
    let rows = app.view.lists.rows.len();
    match key.code {
        ui::key::DOWN if rows > 0 => app.view.selected = Some(app.view.selected.map_or(0, |i| (i + 1).min(rows - 1))),
        ui::key::UP if rows > 0 => app.view.selected = Some(app.view.selected.map_or(0, |i| i.saturating_sub(1))),
        ui::key::ENTER => {
            if let Some(i) = app.view.selected {
                out.push(Action::PlayRow(i));
            }
        }
        ui::key::DELETE => {
            if let Some(i) = app.view.selected {
                actions::remove_row(app, i);
            }
        }
        _ => {}
    }
}

/// The page between the sidebar and the queue.
fn page(app: &mut App, ui: &mut Ui, out: &mut Vec<Action>) {
    let right = if app.queue_open { ui.w - QUEUE_W } else { ui.w };
    let r = rect(SIDEBAR_W + 1, BODY_Y, right - SIDEBAR_W - 1, bar_y(ui) - BODY_Y);
    if app.view.searching() || app.view.page == Page::Songs {
        let status_y = bar_y(ui) - 21;
        tracks::list(app, ui, rect(r.x, r.y, r.w, status_y - r.y), out);
        draw::fill(ui, rect(r.x, status_y, r.w, 1), theme::line());
        let count = draw::count(app.view.lists.rows.len(), "song");
        draw::text(ui, meokit::gfx::Font::Small, r.x + 8, status_y, r.w - 16, 20, &count, theme::text2());
        return;
    }
    match app.view.page {
        Page::Albums => pages::albums(app, ui, r, out),
        Page::Artists => pages::artists(app, ui, r, out),
        Page::Album { .. } => {
            let Some(album) = app.view.album(&app.catalog) else { return };
            let top = pages::album_head(app, ui, r, album, out);
            tracks::list(app, ui, rect(r.x, top, r.w, bar_y(ui) - top), out);
        }
        _ => {
            let top = pages::list_head(app, ui, r, out);
            tracks::list(app, ui, rect(r.x, top, r.w, bar_y(ui) - top), out);
        }
    }
}

fn frame(app: &mut App, ui: &mut Ui) {
    // at log out, shut down and restart Music ends at once: going on without a window would hold the system up
    ui.intercept_close(true);
    if ui.close_requested() {
        app.ending = ui.close_reason() != ui::CloseReason::Close;
        ui.close();
    }
    ui.edge_to_edge();
    if let Some(path) = ui.open_requested_path() {
        app.open(&path);
        ui.request_frame();
    }
    let wait = app.work();
    app.view.refresh(&app.catalog, app.history_changes);
    let mut out = Vec::new();
    app.covers.start_frame();
    menus::menubar(app, ui, &mut out);
    keys(app, ui, &mut out);
    chrome::toolbar(app, ui, &mut out);
    if !app.has_player() {
        pages::empty(ui, rect(0, BODY_Y, ui.w, ui.h - BODY_Y), &mut out);
    } else {
        // the panel and the bar follow the size of the window through these
        chrome::sidebar(app, ui, &mut out);
        page(app, ui, &mut out);
        if app.queue_open {
            queue_panel::panel(app, ui, rect(ui.w - QUEUE_W, BODY_Y, QUEUE_W, bar_y(ui) - BODY_Y), &mut out);
        }
        chrome::player_bar(app, ui, &mut out);
    }
    // before the menu and the dialog, which lie over the pictures
    let (arrived, pictures) = app.covers.work();
    if arrived {
        ui.request_frame();
    }
    actions::menu(app, ui);
    actions::dialog(app, ui);
    for action in out {
        actions::apply(app, ui, action);
    }
    if pictures {
        ui.request_frame_in(15);
    }
    if let Some(ms) = wait {
        ui.request_frame_in(ms);
    }
    // a new start of the app asks for this window: a new one opens in front, and the sound goes on
    ui.request_frame_in(instance::CHECK_MS);
    if let Some(request) = app.instance.asked() {
        if let Some(path) = request.file {
            app.open(&path);
        }
        app.reopen = true;
        ui.close();
    }
}

/// Goes on without a window while music plays, and for `KEEP_PAUSED_MS` while it is paused, so that it can be
/// resumed from Quick controls or the lock screen. True when the window is asked for, false when there is nothing
/// left to do.
fn play_on(app: &mut App) -> bool {
    let mut paused_at = None;
    loop {
        if let Some(request) = app.instance.asked() {
            if let Some(path) = request.file {
                app.open(&path);
            }
            return true;
        }
        let wait = app.work().unwrap_or(instance::CHECK_MS).min(instance::CHECK_MS);
        if app.playback.playing() {
            paused_at = None;
        } else if !app.playback.engine.is_active() || !app.now_playing.is_published() {
            return false;
        } else {
            // paused from outside: the position is saved now, for the process may be ended without notice
            if paused_at.is_none() {
                app.playback.save(&app.catalog);
            }
            if sys::now_ms().wrapping_sub(*paused_at.get_or_insert_with(sys::now_ms)) >= KEEP_PAUSED_MS {
                return false;
            }
        }
        app.covers.work();
        // a command ends the wait at once; without an entry there is nothing to wait for but the time
        match app.now_playing.take(wait) {
            Some(button) => app.command(button),
            None if !app.now_playing.is_published() => sys::sleep_ms(wait),
            None => {}
        }
    }
}

/// How long a paused player stays without a window.
const KEEP_PAUSED_MS: u32 = 10 * 60 * 1000;

/// `music --previews [pictures]`: no window. Answers requests on its standard input and output, for the tags and
/// picture of songs, or for picture files; the app starts it without any permission.
fn serve_previews(pictures: bool) {
    let mut pipes = thumbs_helper::Stdio::open();
    if pictures {
        thumbs::server::serve(&mut pipes, thumbs_helper::unzip);
    } else {
        song_helper::serve(&mut pipes, thumbs_helper::unzip);
    }
}

pub fn main(args: Vec<String>) {
    if args.get(1).is_some_and(|a| a == "--previews") {
        return serve_previews(args.get(2).is_some_and(|a| a == "pictures"));
    }
    let data = catalog::data_folder();
    // the running player has another working folder, so it is handed the whole path
    let file = args.get(1).filter(|p| !p.is_empty()).map(|p| match fs::current_dir() {
        Some(dir) if !p.starts_with('/') => fs::join(&dir, p),
        _ => p.clone(),
    });
    let Some(instance) = instance::Instance::start(&data, file.as_deref()) else { return };
    let catalog = catalog::Catalog::open();
    let playback = playback::Playback::open(&catalog);
    let mut app = App {
        catalog,
        playback,
        view: View::new(),
        queue_open: false,
        menu: None,
        dialog: None,
        seeking: None,
        history_changes: 0,
        instance,
        reopen: false,
        ending: false,
        covers: covers::Covers::new(),
        now_playing: now_playing::NowPlaying::new(),
    };
    if let Some(path) = &file {
        app.open(path);
    }
    loop {
        app.reopen = false;
        if !ui::run("Music", WINDOW_W, WINDOW_H, |ui| frame(&mut app, ui)) {
            break; // no display
        }
        app.playback.save(&app.catalog);
        if !app.reopen && (app.ending || !play_on(&mut app)) {
            break;
        }
    }
    app.playback.save(&app.catalog);
    app.playback.engine.stop();
    app.instance.leave();
}
