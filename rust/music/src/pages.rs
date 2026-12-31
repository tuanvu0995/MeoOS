//! The pages above or instead of a track list: the album grid, the head of an album or playlist, the artists and
//! the empty library.

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use musiccore::library::SongId;
use meokit::gfx::Font;
use meokit::ui::theme::{self, BORDER};
use meokit::ui::{Rect, Ui, FILL};

use super::actions::{Action, Menu};
use super::draw::{self, corner, rect};
use super::view::Page;
use super::{bar_y, App, BODY_Y};

const COVER: i32 = 128;
const GAP: i32 = 12;
/// The distance from one row of the album grid to the next: the cover and two lines under it.
const CELL_H: i32 = COVER + 54;
const ARTISTS_W: i32 = 184;

/// The cover and the two lines under it. `second` is the artist, or the year on the artist's own page.
fn tile(app: &App, ui: &mut Ui, x: i32, y: i32, album: usize, second: Second, out: &mut Vec<Action>) {
    let lib = app.catalog.songs();
    let a = &app.view.lists.albums.list[album];
    let (title, artist) = (lib.text(a.title), lib.text(a.artist));
    let r = rect(x, y, COVER, CELL_H - GAP);
    let at = ui.area(r);
    app.cover(ui, rect(x, y, COVER, COVER), app.view.lists.albums.songs_of(album), theme::bg());
    let name = if title.is_empty() { "No album" } else { title };
    draw::text(ui, Font::Body, x, y + 133, COVER, 18, name, theme::fg());
    let under = match second {
        Second::Artist if artist.is_empty() => String::from("Various artists"),
        Second::Artist => artist.to_string(),
        Second::Year if a.year == 0 => String::new(),
        Second::Year => format!("{}", a.year),
    };
    draw::text(ui, Font::Small, x, y + 153, COVER, 16, &under, theme::text2());
    if at.clicked {
        out.push(Action::Go(Page::Album { title: title.to_string(), artist: artist.to_string() }));
    }
}

#[derive(Clone, Copy)]
enum Second {
    Artist,
    Year,
}

pub fn albums(app: &App, ui: &mut Ui, r: Rect, out: &mut Vec<Action>) {
    let count = app.view.lists.albums.list.len();
    let columns = ((r.w - 2 * GAP + GAP) / (COVER + GAP)).max(1);
    let rows = (count as i32 + columns - 1) / columns;
    // the columns share the width; a cover stands at the left of its column
    let cell = (r.w - 2 * GAP - GAP * (columns - 1)) * 10 / columns;
    ui.region(r, |ui| {
        ui.scroll_view(FILL, rows * CELL_H + GAP, CELL_H / 3, |ui, view| {
            for row in 0..rows {
                let top = GAP + row * CELL_H;
                if !view.is_visible(top, CELL_H) {
                    continue;
                }
                for column in 0..columns {
                    let i = (row * columns + column) as usize;
                    if i < count {
                        let x = view.rect.x + GAP + (column * (cell + GAP * 10) + 5) / 10;
                        tile(app, ui, x, view.screen_y(top), i, Second::Artist, out);
                    }
                }
            }
        });
    });
}

/// Buttons side by side from (x, y), the first two of them "Play" and "Shuffle", which are off when there is
/// nothing to play; returns the number of the one that was pressed.
fn buttons(ui: &mut Ui, x: i32, y: i32, w: i32, playable: bool, labels: &[&str]) -> Option<usize> {
    let mut pressed = None;
    ui.region(rect(x, y, w, theme::CTRL_H), |ui| {
        ui.row(|ui| {
            for (i, label) in labels.iter().enumerate() {
                let on = playable || i > 1;
                let hit = if i == 0 { ui.primary_button_enabled(label, on) } else { ui.button_enabled(label, on) };
                if hit {
                    pressed = Some(i);
                }
            }
        });
    });
    pressed
}

/// The head of an album page. Returns where the list below it starts.
pub fn album_head(app: &App, ui: &mut Ui, r: Rect, album: usize, out: &mut Vec<Action>) -> i32 {
    let lib = app.catalog.songs();
    let a = &app.view.lists.albums.list[album];
    let songs = app.view.lists.albums.songs_of(album);
    app.cover(ui, rect(r.x + GAP, BODY_Y + GAP, COVER, COVER), songs, theme::bg());
    let (x, w) = (r.x + 152, r.w - 160);
    let name = if a.title.is_empty() { "No album" } else { lib.text(a.title) };
    draw::title(ui, x, BODY_Y + 39, w, 32, name);
    let artist = if a.artist.is_empty() { "Various artists" } else { lib.text(a.artist) };
    draw::text(ui, Font::Body, x, BODY_Y + 74, w, 20, artist, theme::fg());
    let mut about = String::new();
    if a.year > 0 {
        about = format!("{}, ", a.year);
    }
    about += &format!("{}, {} min", draw::count(songs.len(), "song"), (a.duration_ms + 30_000) / 60_000);
    draw::text(ui, Font::Small, x, BODY_Y + 93, w, 20, &about, theme::text2());
    match buttons(ui, x, BODY_Y + 120, w, true, &["Play", "Shuffle", "Add to playlist"]) {
        Some(0) => out.push(Action::PlayAll),
        Some(1) => out.push(Action::ShuffleAll),
        Some(_) => out.push(Action::Open(Menu::AddTo(songs.to_vec()), (x + 129, BODY_Y + 140))),
        None => {}
    }
    BODY_Y + 152
}

/// The head of a playlist, or of Favourites, Recent and Most played. Returns where the list starts.
pub fn list_head(app: &App, ui: &mut Ui, r: Rect, out: &mut Vec<Action>) -> i32 {
    let lib = app.catalog.songs();
    let rows = &app.view.lists.rows;
    // a song of each of the first four albums
    let mut four: Vec<SongId> = Vec::new();
    let mut ms = 0u64;
    for row in rows {
        if let Some(id) = row.song {
            let song = lib.song(id);
            ms += u64::from(song.duration_ms);
            if four.len() < 4 && !four.iter().any(|&other| lib.song(other).album == song.album) {
                four.push(id);
            }
        }
    }
    let (cx, cy) = (r.x + GAP, BODY_Y + GAP);
    if four.len() == 4 {
        for (i, id) in four.iter().enumerate() {
            let tile = rect(cx + (i as i32 % 2) * 48, cy + (i as i32 / 2) * 48, 48, 48);
            // only the outer corners of the four are rounded
            let outer = [corner::TOP_LEFT, corner::TOP_RIGHT, corner::BOTTOM_LEFT, corner::BOTTOM_RIGHT][i];
            app.cover_corners(ui, tile, core::slice::from_ref(id), theme::bg(), outer);
        }
    } else {
        app.cover(ui, rect(cx, cy, 96, 96), &four[..four.len().min(1)], theme::bg());
    }
    let (name, own) = match &app.view.page {
        Page::Playlist(name) => (name.as_str(), app.catalog.playlists.iter().position(|p| &p.name == name)),
        Page::Favourites => ("Favourites", None),
        Page::Recent => ("Recent", None),
        _ => ("Most played", None),
    };
    let (x, w) = (r.x + 120, r.w - 128);
    draw::title(ui, x, BODY_Y + 27, w, 32, name);
    let about = format!("{}, {} min", draw::count(rows.len(), "song"), (ms + 30_000) / 60_000);
    draw::text(ui, Font::Small, x, BODY_Y + 61, w, 20, &about, theme::text2());
    let labels: &[&str] = if own.is_some() { &["Play", "Shuffle", "Rename"] } else { &["Play", "Shuffle"] };
    let playable = rows.iter().any(|row| row.song.is_some_and(|id| !lib.song(id).broken));
    match buttons(ui, x, BODY_Y + 88, w, playable, labels) {
        Some(0) => out.push(Action::PlayAll),
        Some(1) => out.push(Action::ShuffleAll),
        Some(_) => {
            if let Some(i) = own {
                out.push(Action::AskRename(i));
            }
        }
        None => {}
    }
    BODY_Y + 120
}

/// The names at the left, the chosen artist's albums at the right.
pub fn artists(app: &App, ui: &mut Ui, r: Rect, out: &mut Vec<Action>) {
    let lib = app.catalog.songs();
    let list = &app.view.lists.artists;
    let name_of = |i: usize| {
        let name = lib.text(list[i].name);
        if name.is_empty() {
            "Various artists"
        } else {
            name
        }
    };
    draw::fill(ui, rect(r.x + ARTISTS_W, r.y, BORDER, r.h), theme::line());
    ui.region(rect(r.x, r.y + 4, ARTISTS_W, r.h - 4), |ui| {
        ui.scroll_view(FILL, list.len() as i32 * 24, 24, |ui, view| {
            for i in view.visible_rows(24, list.len()) {
                let line = rect(view.rect.x, view.screen_y(i as i32 * 24), view.rect.w, 24);
                let at = ui.area(line);
                let chosen = lib.text(list[i].name) == app.view.artist;
                if chosen {
                    draw::fill(ui, line, theme::accent());
                } else if at.hover {
                    draw::fill(ui, line, theme::hover_bg());
                }
                let ink = if chosen { theme::on_accent() } else { theme::fg() };
                draw::text(ui, Font::Body, line.x + 8, line.y, line.w - 48, 24, name_of(i), ink);
                let albums = format!("{}", list[i].albums.len());
                draw::text_right(ui, Font::Small, line.x + line.w - 8, line.y, 24, &albums, ink);
                if at.clicked {
                    out.push(Action::Artist(lib.text(list[i].name).to_string()));
                }
            }
        });
    });
    let Some(artist) = list.iter().position(|a| lib.text(a.name) == app.view.artist) else { return };
    let x = r.x + ARTISTS_W + 1 + GAP;
    let w = r.x + r.w - x - GAP;
    draw::title(ui, x, BODY_Y + 15, w, 32, name_of(artist));
    // the newest first
    let albums: Vec<usize> = list[artist].albums.iter().rev().copied().collect();
    let songs: usize = albums.iter().map(|&a| app.view.lists.albums.list[a].songs.len()).sum();
    let about = format!("{}, {}", draw::count(albums.len(), "album"), draw::count(songs, "song"));
    draw::text(ui, Font::Small, x, BODY_Y + 49, w, 20, &about, theme::text2());
    match buttons(ui, x, BODY_Y + 76, w, true, &["Play", "Shuffle"]) {
        Some(0) => out.push(Action::PlayArtist(false)),
        Some(1) => out.push(Action::PlayArtist(true)),
        _ => {}
    }
    let top = BODY_Y + 108;
    let columns = ((w + GAP) / (COVER + GAP)).max(1) as usize;
    let rows = albums.len().div_ceil(columns) as i32;
    ui.region(rect(x, top, w + GAP, bar_y(ui) - top), |ui| {
        ui.scroll_view(FILL, rows * CELL_H, CELL_H / 3, |ui, view| {
            for (i, &album) in albums.iter().enumerate() {
                let y = (i / columns) as i32 * CELL_H;
                if view.is_visible(y, CELL_H) {
                    let x = view.rect.x + (i % columns) as i32 * (COVER + GAP);
                    tile(app, ui, x, view.screen_y(y), album, Second::Year, out);
                }
            }
        });
    });
}

pub fn empty(ui: &mut Ui, r: Rect, out: &mut Vec<Action>) {
    let top = r.y + (r.h - 117) / 2;
    let middle = r.x + r.w / 2;
    draw::app_tile(ui, rect(middle - 24, top, 48, 48));
    let title = "No music yet";
    let w = meokit::gfx::text_width(Font::Bold, title);
    draw::text(ui, Font::Bold, middle - w / 2, top + 66, w, 18, title, theme::fg());
    // the two buttons, centred: their widths as the toolkit makes them
    let width = |label: &str| meokit::gfx::text_width(Font::Small, label) + 2 * (theme::BTN_PAD + BORDER);
    let total = width("Open Music folder") + theme::ROW_GAP + width("Add folder");
    ui.region(rect(middle - total / 2, top + 97, total, theme::CTRL_H), |ui| {
        ui.row(|ui| {
            if ui.button("Open Music folder") {
                out.push(Action::OpenMusic);
            }
            if ui.primary_button("Add folder") {
                out.push(Action::AskFolder);
            }
        });
    });
}
