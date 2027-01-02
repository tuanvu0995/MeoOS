//! The entry of the player in Quick controls and on the lock screen (meokit::media, docs/ui/media-controls.md):
//! published when the song, the state or the picture changes, removed when nothing is loaded.

use musiccore::library::SongId;
use meokit::media::{Button, Entry, COVER};

use super::{covers, App};

pub struct NowPlaying {
    entry: Entry,
    /// What was published: the song, whether it plays, and whether with its picture.
    shown: Option<(SongId, bool, bool)>,
}

impl NowPlaying {
    pub fn new() -> NowPlaying {
        NowPlaying { entry: Entry::new(), shown: None }
    }

    pub fn is_published(&self) -> bool {
        self.entry.is_published()
    }

    /// Publishes again at the next [`update`]: another file may now have the number of the song published.
    pub fn forget(&mut self) {
        self.shown = None;
    }

    /// The next command, waiting at most `timeout_ms`.
    pub fn take(&mut self, timeout_ms: u32) -> Option<Button> {
        self.entry.wait(timeout_ms)
    }

    pub fn remove(&mut self) {
        self.entry.remove();
        self.shown = None;
    }
}

/// Brings the entry up to date with what plays.
pub fn update(app: &mut App) {
    if !app.now_playing.entry.is_supported() {
        return;
    }
    // a song is published once it was started; a restored queue that was never played is not
    let id = app.playback.current().filter(|_| app.playback.engine.is_active());
    let Some(id) = id else {
        app.now_playing.remove();
        return;
    };
    let playing = app.playback.playing();
    if app.now_playing.shown == Some((id, playing, true)) {
        return;
    }
    let library = app.catalog.songs();
    let song = library.song(id);
    let picture = (song.cover != 0)
        .then(|| covers::Source { path: library.path(id), size: song.stamp.size, cover: song.cover })
        .and_then(|source| app.covers.pixels(&source, COVER as i32));
    let now = (id, playing, picture.is_some());
    if app.now_playing.shown != Some(now) {
        let (title, artist) = (library.text(song.title), library.text(song.artist));
        if app.now_playing.entry.publish(title, artist, playing, picture.as_deref()) {
            app.now_playing.shown = Some(now);
        }
    }
}
