//! The menus of the window (docs/apps/music.md). An item carries out the same action as its button; one that could do
//! nothing now is disabled.

use alloc::vec::Vec;

use musiccore::queue::Repeat;
use meokit::ui::{Menu, Ui};

use super::actions::Action;
use super::view::Page;
use super::App;

/// Declares the menus and takes what was chosen or pressed. Call it first in every frame.
pub fn menubar(app: &App, ui: &mut Ui, out: &mut Vec<Action>) {
    // without songs the window shows neither the sidebar nor the player
    let library = app.has_player();
    let current = app.playback.current();
    let selected = app.view.selected.and_then(|row| app.view.lists.rows.get(row)).and_then(|row| row.song);
    let shown = selected.or(current);
    // as the Play button: off only when there is nothing it could start
    let playable = current.is_some() || app.view.page_songs(&app.catalog).next().is_some();
    let repeat = app.playback.queue.repeat();
    let shuffle = app.playback.queue.shuffle();
    // the page that is shown has the tick; search results are none of them
    let on = |page: Page| !app.view.searching() && app.view.page == page;
    ui.menubar(
        "Music",
        &[
            Menu::new("File")
                .item("New playlist...", "Ctrl+N")
                .enabled(library)
                .item("Add folder...", "")
                .sep()
                .item("Show in Files", "")
                .enabled(shown.is_some()),
            Menu::new("Playback")
                // Space is taken by the window itself, so that typing in a field stays typing
                .item_hint("Play or pause", "Space")
                .enabled(playable)
                .item("Previous", "")
                .enabled(current.is_some())
                .item("Next", "")
                .enabled(current.is_some())
                .sep()
                .check("Shuffle", "", shuffle)
                .enabled(library)
                .check("Repeat all", "", repeat == Repeat::All)
                .enabled(library)
                .check("Repeat one", "", repeat == Repeat::One)
                .enabled(library),
            Menu::new("View")
                .check("Albums", "", on(Page::Albums))
                .enabled(library)
                .check("Artists", "", on(Page::Artists))
                .enabled(library)
                .check("Songs", "", on(Page::Songs))
                .enabled(library)
                .sep()
                .check("Queue", "Ctrl+U", app.queue_open)
                .enabled(library),
        ],
    );
    let other = |to: Repeat| Action::SetRepeat(if repeat == to { Repeat::Off } else { to });
    if ui.menu_item("File/New playlist...") {
        out.push(Action::NewPlaylist(Vec::new()));
    }
    if ui.menu_item("File/Add folder...") {
        out.push(Action::AskFolder);
    }
    if let Some(id) = shown.filter(|_| ui.menu_item("File/Show in Files")) {
        out.push(Action::ShowInFiles(id));
    }
    if ui.menu_item("Playback/Play or pause") {
        out.push(Action::Toggle);
    }
    if ui.menu_item("Playback/Previous") {
        out.push(Action::Previous);
    }
    if ui.menu_item("Playback/Next") {
        out.push(Action::Next);
    }
    if ui.menu_item("Playback/Shuffle") {
        out.push(Action::Shuffle);
    }
    if ui.menu_item("Playback/Repeat all") {
        out.push(other(Repeat::All));
    }
    if ui.menu_item("Playback/Repeat one") {
        out.push(other(Repeat::One));
    }
    if ui.menu_item("View/Albums") {
        out.push(Action::Go(Page::Albums));
    }
    if ui.menu_item("View/Artists") {
        out.push(Action::Go(Page::Artists));
    }
    if ui.menu_item("View/Songs") {
        out.push(Action::Go(Page::Songs));
    }
    if ui.menu_item("View/Queue") {
        out.push(Action::ToggleQueue);
    }
}
