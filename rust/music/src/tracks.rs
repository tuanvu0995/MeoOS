//! The track list: all songs, an album, a playlist or a search, with its header row.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

use musiccore::views::SortBy;
use meokit::gfx::Font;
use meokit::ui::theme::{self, BORDER};
use meokit::ui::{Rect, Ui, FILL};

use super::actions::{Action, Menu};
use super::draw::{self, rect};
use super::view::Page;
use super::App;

const ROW: i32 = 22;

/// Which columns a list has.
#[derive(Clone, Copy, PartialEq)]
enum Style {
    /// Title, artist, album, time; the header sorts.
    Songs,
    /// Number, title, favourite, time.
    Album,
    /// Number, title, artist, time.
    Numbered,
}

struct Columns {
    style: Style,
    number: i32,
    title: i32,
    artist: i32,
    album: i32,
    time_right: i32,
    title_end: i32,
}

fn columns(style: Style, r: &Rect) -> Columns {
    let right = r.x + r.w;
    let time_right = right - 8;
    let time = time_right - 48;
    let wide = r.w >= 600;
    let column = if wide { 160 } else { 144 };
    let (title, artist, album) = match style {
        Style::Songs => (r.x + 28, time - 2 * column, time - column),
        Style::Album => (r.x + 40, time, time),
        Style::Numbered => (r.x + 40, time - column, time),
    };
    let title_end = if style == Style::Album { right - 104 } else { artist - 8 };
    Columns { style, number: r.x + 24, title, artist, album, time_right, title_end }
}

/// What one row shows.
struct Shown {
    title: String,
    artist: String,
    album: String,
    time: String,
    number: String,
    favourite: bool,
    missing: bool,
    broken: bool,
    current: bool,
}

fn shown(app: &App, i: usize) -> Shown {
    let row = app.view.lists.rows[i];
    let lib = app.catalog.songs();
    let playlist = match &app.view.page {
        Page::Playlist(name) if !app.view.searching() => app.catalog.playlists.iter().find(|p| &p.name == name),
        _ => None,
    };
    let in_album = matches!(app.view.page, Page::Album { .. }) && !app.view.searching();
    let number = if in_album {
        row.song.map(|id| lib.song(id).track).filter(|&n| n > 0).map_or_else(|| format!("{}", i + 1), |n| format!("{n}"))
    } else {
        format!("{}", i + 1)
    };
    match row.song {
        Some(id) => {
            let song = lib.song(id);
            let path = lib.path(id);
            Shown {
                title: lib.text(song.title).into(),
                artist: lib.text(song.artist).into(),
                album: lib.text(song.album).into(),
                time: draw::duration(u64::from(song.duration_ms)),
                number,
                favourite: app.catalog.history.get(&path).favourite,
                missing: false,
                broken: song.broken,
                current: app.playback.current() == Some(id),
            }
        }
        None => {
            // a line of a playlist whose file is gone: what the playlist remembers of it
            let entry = playlist.and_then(|p| p.entries.get(row.entry));
            let label = entry.map_or("", |e| e.label.as_str());
            let title = label.split_once(" - ").map_or(label, |(_, t)| t);
            let file = entry.map_or("", |e| e.path.rsplit('/').next().unwrap_or(""));
            Shown {
                title: if title.is_empty() { file.into() } else { title.into() },
                artist: String::new(),
                album: String::new(),
                time: entry.and_then(|e| e.seconds).map_or_else(String::new, |s| draw::duration(u64::from(s) * 1000)),
                number,
                favourite: false,
                missing: true,
                broken: false,
                current: false,
            }
        }
    }
}

fn header(app: &App, ui: &mut Ui, r: Rect, c: &Columns, out: &mut Vec<Action>) {
    let ink = theme::text2();
    let mut cell = |ui: &mut Ui, x: i32, w: i32, name: &str, by: Option<SortBy>| {
        draw::text(ui, Font::Body, x, r.y, w, ROW, name, ink);
        if let Some(by) = by {
            if ui.area(rect(x, r.y, w, ROW)).clicked {
                out.push(Action::Sort(by));
            }
        }
    };
    let sortable = c.style == Style::Songs || app.view.searching();
    let by = |b| if sortable { Some(b) } else { None };
    if c.style != Style::Songs {
        cell(ui, c.number, 16, "#", None);
    }
    cell(ui, c.title, c.title_end - c.title, "Title", by(SortBy::Title));
    if c.style != Style::Album {
        cell(ui, c.artist, c.album - c.artist - 8, "Artist", by(SortBy::Artist));
    }
    if c.style == Style::Songs {
        cell(ui, c.album, c.time_right - 48 - c.album, "Album", by(SortBy::Album));
    }
    cell(ui, c.time_right - 32, 32, "Time", by(SortBy::Duration));
    draw::fill(ui, rect(r.x, r.y + ROW, r.w, BORDER), theme::line());
}

fn row(ui: &mut Ui, c: &Columns, r: Rect, s: &Shown, selected: bool) {
    let (ink, dim) = if selected {
        draw::fill(ui, r, theme::accent());
        (theme::on_accent(), theme::on_accent())
    } else if s.current {
        (theme::accent_line(), theme::fg())
    } else if s.missing {
        (theme::text2(), theme::text2())
    } else {
        (theme::fg(), theme::fg())
    };
    if s.current {
        let x = if c.style == Style::Songs { r.x + 9 } else { c.number - 1 };
        ui.canvas().icon10("play", x, r.y + 6, if selected { ink } else { theme::accent_line() });
    }
    if c.style != Style::Songs && !s.current {
        draw::text(ui, Font::Body, c.number, r.y, 16, ROW, &s.number, dim);
    }
    draw::text(ui, Font::Body, c.title, r.y, c.title_end - c.title, ROW, &s.title, ink);
    if c.style != Style::Album {
        let (text, color) = if s.broken {
            ("Can't play", if selected { ink } else { theme::danger() })
        } else if s.missing {
            ("Not found", dim)
        } else {
            (s.artist.as_str(), dim)
        };
        draw::text(ui, Font::Body, c.artist, r.y, c.album - c.artist - 8, ROW, text, color);
    } else if s.broken {
        draw::text_right(ui, Font::Body, c.title_end, r.y, ROW, "Can't play", if selected { ink } else { theme::danger() });
    }
    if c.style == Style::Songs {
        draw::text(ui, Font::Body, c.album, r.y, c.time_right - 48 - c.album, ROW, &s.album, dim);
    }
    if c.style == Style::Album && s.favourite {
        ui.canvas().icon10("heart", r.x + r.w - 96, r.y + 6, if selected { ink } else { theme::accent_line() });
    }
    if !s.broken {
        draw::text_right(ui, Font::Body, c.time_right, r.y, ROW, &s.time, dim);
    }
}

/// The list in `r`, header included.
pub fn list(app: &mut App, ui: &mut Ui, r: Rect, out: &mut Vec<Action>) {
    let style = match app.view.page {
        _ if app.view.searching() => Style::Songs,
        Page::Songs => Style::Songs,
        Page::Album { .. } => Style::Album,
        _ => Style::Numbered,
    };
    let c = columns(style, &r);
    header(app, ui, r, &c, out);
    let body = rect(r.x, r.y + ROW + BORDER, r.w, r.h - ROW - BORDER);
    let count = app.view.lists.rows.len();
    let app = &*app;
    ui.region(body, |ui| {
        ui.scroll_view(FILL, count as i32 * ROW, ROW, |ui, view| {
            for i in view.visible_rows(ROW, count) {
                let line = rect(view.rect.x, view.screen_y(i as i32 * ROW), view.rect.w, ROW);
                let at = ui.area(line);
                let s = shown(app, i);
                row(ui, &c, line, &s, app.view.selected == Some(i));
                if at.double {
                    out.push(Action::PlayRow(i));
                } else if at.clicked {
                    out.push(Action::Select(i));
                }
                if at.menu {
                    out.push(Action::Select(i));
                    out.push(Action::Open(Menu::Song(i), ui.mouse));
                }
            }
        });
    });
}
