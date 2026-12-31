//! What the user asked for in a frame, carried out after it is drawn; the context menus and the dialogs.

use alloc::string::{String, ToString};
use alloc::vec::Vec;

use musiccore::library::SongId;
use musiccore::queue::Repeat;
use musiccore::views::SortBy;
use meokit::ui::Ui;

use super::view::Page;
use super::App;

pub enum Action {
    Go(Page),
    GoAlbumOf(SongId),
    Back,
    Forward,
    Artist(String),
    Sort(SortBy),
    Select(usize),
    PlayRow(usize),
    PlayAll,
    ShuffleAll,
    PlayArtist(bool),
    Toggle,
    Next,
    Previous,
    Seek(u64),
    Volume(u8),
    Shuffle,
    Repeat,
    SetRepeat(Repeat),
    ShowInFiles(SongId),
    ToggleQueue,
    SkipTo(usize),
    ClearQueue,
    Open(Menu, (i32, i32)),
    NewPlaylist(Vec<SongId>),
    AskRename(usize),
    AskFolder,
    OpenMusic,
}

#[derive(Clone)]
pub enum Menu {
    /// Of a row of the track list.
    Song(usize),
    /// The playlists to add these songs to.
    AddTo(Vec<SongId>),
    /// Of a song of the queue.
    Queued(usize),
    /// Of a playlist in the sidebar.
    Playlist(usize),
}

pub enum Dialog {
    New { name: String, songs: Vec<SongId> },
    Rename { index: usize, name: String },
    Folder { path: String },
}

pub fn apply(app: &mut App, ui: &mut Ui, action: Action) {
    match action {
        Action::Go(page) => {
            if matches!(page, Page::Playlist(_)) {
                app.catalog.load_playlists();
            }
            app.view.go(page)
        }
        Action::GoAlbumOf(id) => {
            app.view.refresh(&app.catalog, app.history_changes);
            let lib = app.catalog.songs();
            let albums = &app.view.lists.albums;
            if let Some(a) = (0..albums.list.len()).find(|&a| albums.songs_of(a).contains(&id)) {
                let a = &albums.list[a];
                let page = Page::Album { title: lib.text(a.title).to_string(), artist: lib.text(a.artist).to_string() };
                app.view.go(page);
            }
        }
        Action::Back => app.view.back(),
        Action::Forward => app.view.forward(),
        Action::Artist(name) => app.view.artist = name,
        Action::Sort(by) => app.view.sort = (by, app.view.sort.0 == by && !app.view.sort.1),
        Action::Select(row) => app.view.selected = Some(row),
        Action::PlayRow(row) => play_rows(app, Some(row)),
        Action::PlayAll => {
            app.playback.set_shuffle(false);
            play_rows(app, None);
        }
        Action::ShuffleAll => shuffle_rows(app),
        Action::PlayArtist(shuffled) => play_artist(app, shuffled),
        Action::Toggle => {
            if app.playback.current().is_none() {
                play_page(app);
            } else {
                app.playback.toggle(&app.catalog);
            }
        }
        Action::Next => app.playback.next(&app.catalog),
        Action::Previous => app.playback.previous(&app.catalog),
        Action::Seek(ms) => app.playback.seek(&app.catalog, ms),
        Action::Volume(v) => app.playback.set_volume(v),
        Action::Shuffle => {
            let on = !app.playback.queue.shuffle();
            app.playback.set_shuffle(on);
        }
        Action::Repeat => app.playback.next_repeat(),
        Action::SetRepeat(repeat) => app.playback.queue.set_repeat(repeat),
        Action::ShowInFiles(id) => show_in_files(&app.catalog.songs().path(id)),
        Action::ToggleQueue => app.queue_open = !app.queue_open,
        Action::SkipTo(i) => app.playback.skip_to(&app.catalog, i),
        Action::ClearQueue => app.playback.queue.clear(),
        Action::Open(menu, at) => app.menu = Some((menu, at)),
        Action::NewPlaylist(songs) => app.dialog = Some(Dialog::New { name: String::new(), songs }),
        Action::AskRename(index) => {
            if let Some(p) = app.catalog.playlists.get(index) {
                app.dialog = Some(Dialog::Rename { index, name: p.name.clone() });
            }
        }
        Action::AskFolder => app.dialog = Some(Dialog::Folder { path: String::new() }),
        Action::OpenMusic => {
            let _ = meokit::fs::create_dir(&app.catalog.music);
            open_folder(&app.catalog.music)
        }
    }
    ui.request_frame();
}

fn open_folder(folder: &str) {
    let _ = meokit::sys::launch_args("explorer", &[folder]);
}

/// Opens the folder of the song at `path`.
fn show_in_files(path: &str) {
    open_folder(path.rsplit_once('/').map_or("/", |p| p.0))
}

fn play_rows(app: &mut App, at: Option<usize>) {
    let (songs, start) = app.view.playable(&app.catalog, at);
    if at.is_some() && start.is_none() {
        return; // the row cannot be played
    }
    if !songs.is_empty() {
        app.playback.play_list(&app.catalog, &songs, start.or(Some(0)));
    }
}

fn play_page(app: &mut App) {
    let songs: Vec<SongId> = app.view.page_songs(&app.catalog).collect();
    if !songs.is_empty() {
        app.playback.play_list(&app.catalog, &songs, Some(0));
    }
}

fn shuffle_rows(app: &mut App) {
    let (songs, _) = app.view.playable(&app.catalog, None);
    app.playback.set_shuffle(true);
    app.playback.play_list(&app.catalog, &songs, None);
}

fn play_artist(app: &mut App, shuffled: bool) {
    let lib = app.catalog.songs();
    let lists = &app.view.lists;
    let songs: Vec<SongId> = lists
        .artists
        .iter()
        .find(|a| lib.text(a.name) == app.view.artist)
        .map_or(Vec::new(), |a| a.albums.iter().flat_map(|&i| lists.albums.songs_of(i).iter().copied()).collect());
    app.playback.set_shuffle(shuffled);
    app.playback.play_list(&app.catalog, &songs, if shuffled { None } else { Some(0) });
}

/// Draws the open menu and carries out what is chosen. Call it after everything else.
pub fn menu(app: &mut App, ui: &mut Ui) {
    let Some((menu, (x, y))) = app.menu.clone() else { return };
    match menu {
        Menu::Song(row) => song_menu(app, ui, row, x, y),
        Menu::AddTo(songs) => {
            let names: Vec<String> = app.catalog.playlists.iter().map(|p| p.name.clone()).collect();
            // a menu reads "-" and "!" at the start of an item as a separator and as disabled
            let labels: Vec<String> =
                names.iter().map(|n| if n.starts_with(['-', '!']) { alloc::format!(" {n}") } else { n.clone() }).collect();
            let mut items: Vec<&str> = labels.iter().map(String::as_str).collect();
            items.push("New playlist...");
            let Some(pick) = ui.popup_menu(x, y, &items) else { return };
            app.menu = None;
            match pick {
                Some(i) if i < names.len() => app.catalog.add_to_playlist(&names[i], &songs),
                Some(_) => app.dialog = Some(Dialog::New { name: String::new(), songs }),
                None => {}
            }
            ui.request_frame();
        }
        Menu::Queued(i) => {
            let Some(pick) = ui.popup_menu(x, y, &["Play", "Remove from queue\tDel"]) else { return };
            app.menu = None;
            match pick {
                Some(0) => app.playback.skip_to(&app.catalog, i),
                Some(_) => app.playback.queue.remove(&[i]),
                None => {}
            }
            ui.request_frame();
        }
        Menu::Playlist(i) => {
            let Some(pick) = ui.popup_menu(x, y, &["Rename", "Delete"]) else { return };
            app.menu = None;
            match pick {
                Some(0) => apply(app, ui, Action::AskRename(i)),
                Some(_) => {
                    if let Some(name) = app.catalog.playlists.get(i).map(|p| p.name.clone()) {
                        app.catalog.delete_playlist(&name);
                    }
                    app.view.go(Page::Albums);
                }
                None => {}
            }
            ui.request_frame();
        }
    }
}

/// The playlist that is shown, as a number.
fn shown_playlist(app: &App) -> Option<usize> {
    match &app.view.page {
        Page::Playlist(name) if !app.view.searching() => app.catalog.playlists.iter().position(|p| &p.name == name),
        _ => None,
    }
}

fn song_menu(app: &mut App, ui: &mut Ui, at: usize, x: i32, y: i32) {
    let Some(row) = app.view.lists.rows.get(at).copied() else {
        app.menu = None;
        return;
    };
    let playlist = shown_playlist(app);
    let path = row.song.map(|id| app.catalog.songs().path(id));
    let favourite = path.as_deref().is_some_and(|p| app.catalog.history.get(p).favourite);
    let playable = row.song.is_some_and(|id| !app.catalog.songs().song(id).broken);
    let grey = |label: &'static str, on: bool| -> String { if on { label.into() } else { alloc::format!("!{label}") } };
    let mut items: Vec<String> = alloc::vec![
        grey("Play", playable),
        grey("Play next", playable),
        grey("Add to queue", playable),
        grey("Add to playlist\t>", row.song.is_some()),
        grey(if favourite { "Remove from favourites" } else { "Favourite" }, row.song.is_some()),
        "-".into(),
        grey("Show in Files", row.song.is_some()),
    ];
    if playlist.is_some() {
        items.push("Remove from playlist\tDel".into());
    }
    let items: Vec<&str> = items.iter().map(String::as_str).collect();
    let Some(pick) = ui.popup_menu(x, y, &items) else { return };
    app.menu = None;
    ui.request_frame();
    let Some(pick) = pick else { return };
    if pick == 7 {
        remove_row(app, at);
        return;
    }
    let (Some(id), Some(path)) = (row.song, path) else { return };
    match pick {
        0 => play_rows(app, Some(at)),
        1 => {
            if app.playback.queue.play_next(&[id]) {
                app.playback.toggle(&app.catalog);
            }
        }
        2 => {
            if app.playback.queue.add(&[id]) {
                app.playback.toggle(&app.catalog);
            }
        }
        3 => app.menu = Some((Menu::AddTo(alloc::vec![id]), (x, y))),
        4 => {
            app.catalog.history.set_favourite(&path, !favourite);
            app.catalog.save_history();
            app.history_changes += 1;
        }
        6 => show_in_files(&path),
        _ => {}
    }
}

/// "Del" in a playlist.
pub fn remove_row(app: &mut App, at: usize) {
    if let (Some(playlist), Some(row)) = (shown_playlist(app), app.view.lists.rows.get(at)) {
        let entry = row.entry;
        let p = &app.catalog.playlists[playlist];
        if let Some(path) = p.entries.get(entry).map(|e| e.path.clone()) {
            let name = p.name.clone();
            app.catalog.remove_from_playlist(&name, entry, &path);
        }
    }
}

/// Draws the open dialog. Call it after everything else.
pub fn dialog(app: &mut App, ui: &mut Ui) {
    let Some(dialog) = &mut app.dialog else { return };
    let answer = match dialog {
        Dialog::New { name, .. } => ui.prompt("New playlist", "", name, "Create"),
        Dialog::Rename { name, .. } => ui.prompt("Rename playlist", "", name, "Rename"),
        Dialog::Folder { path } => ui.prompt("Add folder", "", path, "Add"),
    };
    let Some(ok) = answer else { return };
    let dialog = app.dialog.take();
    ui.request_frame();
    if !ok {
        return;
    }
    match dialog {
        Some(Dialog::New { name, songs }) => {
            if let Some(name) = app.catalog.new_playlist(&name) {
                app.catalog.add_to_playlist(&name, &songs);
                app.view.go(Page::Playlist(name));
                app.catalog.version += 1;
            }
        }
        Some(Dialog::Rename { index, name }) => {
            let shown = shown_playlist(app) == Some(index);
            if let Some(name) = app.catalog.rename_playlist(index, &name) {
                if shown {
                    app.view.page = Page::Playlist(name);
                }
                app.catalog.version += 1;
            }
        }
        Some(Dialog::Folder { path }) => {
            app.catalog.add_folder(&path);
        }
        None => {}
    }
}
