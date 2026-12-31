//! What stays around every page: the toolbar, the sidebar and the player bar.

use alloc::format;
use alloc::vec::Vec;

use meokit::gfx::Font;
use meokit::ui::theme::{self, BORDER, CTRL_H, ICON_BTN_W, ICON_TILE, RADIUS};
use meokit::ui::{Icon, Rect, Ui};

use super::actions::{Action, Menu};
use super::draw::{self, rect};
use super::view::Page;
use super::{bar_y, App, BODY_Y, SIDEBAR_W};

/// The size of a line icon in a button or tile.
const ICON10: i32 = 10;

const SEARCH_W: i32 = 168;
const HEADING_H: i32 = 20;
const ITEM_H: i32 = 24;

pub fn toolbar(app: &mut App, ui: &mut Ui, out: &mut Vec<Action>) {
    let on_albums = app.view.page == Page::Albums && !app.view.searching() && app.catalog.songs().len() > 0;
    ui.toolbar(|ui| {
        if ui.icon_button(Icon::Back, app.view.can_go_back()) {
            out.push(Action::Back);
        }
        if ui.icon_button(Icon::Forward, app.view.can_go_forward()) {
            out.push(Action::Forward);
        }
        if on_albums {
            let mut choice = usize::from(app.view.by_year);
            if ui.segmented(&["Title", "Year"], &mut choice) {
                app.view.by_year = choice == 1;
                ui.request_frame();
            }
        } else {
            ui.id_skip(2);
        }
        ui.push_right(SEARCH_W);
        if ui.search_field_w(&mut app.view.search, "Search", SEARCH_W).0 {
            app.view.selected = None;
            ui.request_frame();
        }
    });
}

struct Item<'a> {
    name: &'a str,
    icon: &'static str,
    color: u32,
    page: Page,
}

/// The sidebar. It draws itself: its headings are lower than those of `Ui::sidebar`.
pub fn sidebar(app: &App, ui: &mut Ui, out: &mut Vec<Action>) {
    let h = bar_y(ui) - BODY_Y;
    draw::fill(ui, rect(0, BODY_Y, SIDEBAR_W, h), theme::bar_bg());
    draw::fill(ui, rect(SIDEBAR_W, BODY_Y, BORDER, h), theme::line());
    let item = |name, icon, color, page| Item { name, icon, color, page };
    let library = [
        item("Albums", "disc", theme::teal(), Page::Albums),
        item("Artists", "person", theme::teal(), Page::Artists),
        item("Songs", "note", theme::teal(), Page::Songs),
    ];
    let mut lists = alloc::vec![
        item("Favourites", "heart", theme::pink(), Page::Favourites),
        item("Recent", "clock", theme::pink(), Page::Recent),
        item("Most played", "bars", theme::pink(), Page::MostPlayed),
    ];
    for p in &app.catalog.playlists {
        lists.push(item(&p.name, "list", theme::yellow(), Page::Playlist(p.name.clone())));
    }
    let mut y = BODY_Y + 4;
    heading(ui, y, "Library");
    y += HEADING_H;
    for it in library {
        entry(app, ui, y, it, out);
        y += ITEM_H;
    }
    heading(ui, y, "Playlists");
    let plus = rect(SIDEBAR_W - 22, y, 20, HEADING_H);
    let ink = if ui.area(plus).hover { theme::fg() } else { theme::text2() };
    ui.canvas().icon10("plus", plus.x + 4, plus.y + 4, ink);
    if ui.area(rect(plus.x + 1, plus.y + 1, 18, 18)).clicked {
        out.push(Action::NewPlaylist(Vec::new()));
    }
    y += HEADING_H;
    let items_y = y;
    let room = (bar_y(ui) - items_y) / ITEM_H * ITEM_H;
    let total = lists.len() as i32 * ITEM_H;
    ui.region(rect(0, items_y, SIDEBAR_W, room.min(total)), |ui| {
        ui.scroll_view(room.min(total), total, ITEM_H, |ui, view| {
            for (i, it) in lists.into_iter().enumerate() {
                let top = i as i32 * ITEM_H;
                if view.is_visible(top, ITEM_H) {
                    entry(app, ui, view.screen_y(top), it, out);
                }
            }
        });
    });
}

fn heading(ui: &mut Ui, y: i32, name: &str) {
    draw::text(ui, Font::Small, 8, y, SIDEBAR_W - 30, HEADING_H, name, theme::text2());
}

fn entry(app: &App, ui: &mut Ui, y: i32, it: Item, out: &mut Vec<Action>) {
    let r = rect(0, y, SIDEBAR_W, ITEM_H);
    let at = ui.area(r);
    // the page of an album belongs to "Albums"
    let selected = !app.view.searching()
        && (app.view.page == it.page || (it.page == Page::Albums && matches!(app.view.page, Page::Album { .. })));
    if selected {
        draw::fill(ui, r, theme::accent());
    } else if at.hover {
        draw::fill(ui, r, theme::hover_bg());
    }
    let tile = y + (ITEM_H - ICON_TILE) / 2;
    draw::fill(ui, rect(8, tile, ICON_TILE, ICON_TILE), it.color);
    let inset = (ICON_TILE - ICON10) / 2;
    ui.canvas().icon10(it.icon, 8 + inset, tile + inset, theme::on_accent());
    let ink = if selected { theme::on_accent() } else { theme::fg() };
    draw::text(ui, Font::Body, 32, y, SIDEBAR_W - 40, ITEM_H, it.name, ink);
    if at.clicked {
        out.push(Action::Go(it.page.clone()));
    }
    if at.menu {
        if let Page::Playlist(name) = &it.page {
            if let Some(i) = app.catalog.playlists.iter().position(|p| &p.name == name) {
                out.push(Action::Open(Menu::Playlist(i), ui.mouse));
            }
        }
    }
}

fn button(ui: &mut Ui, x: i32, y: i32, icon: &'static str, on: bool) -> bool {
    let mut clicked = false;
    ui.region(rect(x, y, ICON_BTN_W, CTRL_H), |ui| {
        clicked = ui.glyph_button(icon, true, on);
    });
    clicked
}

pub fn player_bar(app: &mut App, ui: &mut Ui, out: &mut Vec<Action>) {
    let w = ui.w;
    draw::fill(ui, rect(0, bar_y(ui), w, BORDER), theme::line());
    draw::fill(ui, rect(0, bar_y(ui) + BORDER, w, ui.h - bar_y(ui) - BORDER), theme::bar_bg());
    let y = bar_y(ui) + 17;
    now_playing(app, ui, out);
    if button(ui, 228, y, "prev", false) {
        out.push(Action::Previous);
    }
    // off only when there is nothing it could start
    let playable = app.playback.current().is_some() || app.view.page_songs(&app.catalog).next().is_some();
    let playing = app.playback.playing();
    ui.region(rect(254, y, ICON_BTN_W, CTRL_H), |ui| {
        if ui.glyph_button(if playing { "pause" } else { "play" }, playable, playing) {
            out.push(Action::Toggle);
        }
    });
    if button(ui, 280, y, "next", false) {
        out.push(Action::Next);
    }
    seek_bar(app, ui, y, out);
    let queue = &app.playback.queue;
    if button(ui, w - 186, y, "shuffle", queue.shuffle()) {
        out.push(Action::Shuffle);
    }
    let repeat = queue.repeat();
    let icon = if repeat == musiccore::queue::Repeat::One { "repeat1" } else { "repeat" };
    if button(ui, w - 160, y, icon, repeat != musiccore::queue::Repeat::Off) {
        out.push(Action::Repeat);
    }
    if button(ui, w - 134, y, "queue", app.queue_open) {
        out.push(Action::ToggleQueue);
    }
    let mut volume = u32::from(app.playback.volume);
    let slider = Rect { x: w - 80, y, w: 72, h: CTRL_H };
    // nothing comes out: a red speaker struck through, and the slider shows the level but takes nothing
    if app.playback.engine.silent() {
        ui.canvas().icon12("nosound", w - 100, y + 4, theme::text_red());
        ui.track_off(slider, volume, 100);
        return;
    }
    ui.canvas().icon10(if volume == 0 { "mute" } else { "vol" }, w - 99, y + 5, theme::fg());
    let track = ui.track(slider, &mut volume, 100);
    if track.dragging || track.released {
        out.push(Action::Volume(volume as u8));
    }
}

/// The cover, title and artist of the current song; in their place, why nothing is heard.
fn now_playing(app: &App, ui: &mut Ui, out: &mut Vec<Action>) {
    let Some(id) = app.playback.current() else { return };
    let lib = app.catalog.songs();
    let song = lib.song(id);
    let cover = rect(8, bar_y(ui) + 7, 40, 40);
    app.cover(ui, cover, &[id], theme::bar_bg());
    if ui.area(cover).clicked {
        out.push(Action::GoAlbumOf(id));
    }
    draw::text(ui, Font::Body, 60, bar_y(ui) + 8, 160, 20, lib.text(song.title), theme::fg());
    let (second, ink) = match app.playback.problem {
        Some(problem) => (problem, theme::danger()),
        None => (lib.text(song.artist), theme::text2()),
    };
    draw::text(ui, Font::Small, 60, bar_y(ui) + 28, 160, 16, second, ink);
}

fn seek_bar(app: &mut App, ui: &mut Ui, y: i32, out: &mut Vec<Action>) {
    let w = ui.w;
    let (at, length) = app.playback.position(&app.catalog);
    let length32 = u32::try_from(length).unwrap_or(u32::MAX);
    let mut value = app.seeking.unwrap_or(u32::try_from(at).unwrap_or(0));
    let track = ui.track(Rect { x: 350, y, w: (w - 234 - 350).max(RADIUS), h: CTRL_H }, &mut value, length32.max(1));
    if track.released && app.playback.current().is_some() {
        app.seeking = None;
        out.push(Action::Seek(u64::from(value)));
    } else {
        app.seeking = track.dragging.then_some(value);
    }
    let shown = app.seeking.map_or(at, u64::from);
    draw::text_right(ui, Font::Small, 342, y, CTRL_H, &format!("{}", draw::duration(shown)), theme::text2());
    draw::text(ui, Font::Small, w - 226, y, 40, CTRL_H, &draw::duration(length), theme::text2());
}
