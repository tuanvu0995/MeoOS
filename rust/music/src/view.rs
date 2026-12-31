//! What the middle of the window shows: the page, the way back and forth, and the lists made from the library for
//! the page at hand. The lists are made again only when something they come from changes.

use alloc::string::{String, ToString};
use alloc::vec::Vec;

use musiccore::library::SongId;
use musiccore::views::{sort, Albums, Artist, Search, SortBy};

use super::catalog::Catalog;

#[derive(Clone, PartialEq, Eq)]
pub enum Page {
    Albums,
    /// By names: the numbers of songs and albums change with every scan.
    Album { title: String, artist: String },
    Artists,
    Songs,
    Favourites,
    Recent,
    MostPlayed,
    Playlist(String),
}

#[derive(Default)]
pub struct History {
    back: Vec<Page>,
    forward: Vec<Page>,
}

/// Pages kept for "back".
const DEPTH: usize = 50;

pub struct View {
    pub page: Page,
    history: History,
    pub search: String,
    pub by_year: bool,
    pub sort: (SortBy, bool),
    /// The artist picked on the Artists page.
    pub artist: String,
    /// The selected row of the track list.
    pub selected: Option<usize>,
    pub lists: Lists,
}

/// One row of a track list: a song, or a line of a playlist whose file is not in the library.
#[derive(Clone, Copy)]
pub struct Row {
    pub song: Option<SongId>,
    /// Its place in the playlist that is shown.
    pub entry: usize,
}

#[derive(Default)]
pub struct Lists {
    key: Option<(u32, u32, Page, String, bool, u8, bool)>,
    pub albums: Albums,
    pub artists: Vec<Artist>,
    pub rows: Vec<Row>,
}

impl View {
    pub fn new() -> View {
        View {
            page: Page::Albums,
            history: History::default(),
            search: String::new(),
            by_year: false,
            sort: (SortBy::Title, false),
            artist: String::new(),
            selected: None,
            lists: Lists::default(),
        }
    }

    pub fn can_go_back(&self) -> bool {
        !self.history.back.is_empty()
    }

    pub fn can_go_forward(&self) -> bool {
        !self.history.forward.is_empty()
    }

    pub fn go(&mut self, page: Page) {
        self.search.clear();
        if page == self.page {
            return;
        }
        if self.history.back.len() == DEPTH {
            self.history.back.remove(0);
        }
        self.history.back.push(core::mem::replace(&mut self.page, page));
        self.history.forward.clear();
        self.selected = None;
    }

    pub fn back(&mut self) {
        if let Some(page) = self.history.back.pop() {
            self.history.forward.push(core::mem::replace(&mut self.page, page));
            self.selected = None;
        }
    }

    pub fn forward(&mut self) {
        if let Some(page) = self.history.forward.pop() {
            self.history.back.push(core::mem::replace(&mut self.page, page));
            self.selected = None;
        }
    }

    pub fn searching(&self) -> bool {
        !self.search.trim().is_empty()
    }

    /// The songs of the rows that can be played, and the place of row `at` among them.
    pub fn playable(&self, catalog: &Catalog, at: Option<usize>) -> (Vec<SongId>, Option<usize>) {
        let mut songs = Vec::with_capacity(self.lists.rows.len());
        let mut start = None;
        for (i, row) in self.lists.rows.iter().enumerate() {
            let Some(id) = row.song.filter(|&id| !catalog.songs().song(id).broken) else { continue };
            if at == Some(i) {
                start = Some(songs.len());
            }
            songs.push(id);
        }
        (songs, start)
    }

    /// What Play starts with when nothing was played: the songs the page shows, in its order. On Albums these are
    /// all albums as listed, on Artists the chosen artist's.
    pub fn page_songs<'a>(&'a self, catalog: &'a Catalog) -> impl Iterator<Item = SongId> + 'a {
        let lib = catalog.songs();
        let lists = &self.lists;
        let grid = !self.searching();
        let all = grid && self.page == Page::Albums;
        let one = grid && self.page == Page::Artists;
        let albums = (0..lists.albums.list.len()).filter(move |_| all);
        let artist = lists.artists.iter().find(move |a| one && lib.text(a.name) == self.artist);
        let of_artist = artist.into_iter().flat_map(|a| a.albums.iter().copied());
        let grid = albums.chain(of_artist).flat_map(move |i| lists.albums.songs_of(i).iter().copied());
        // the two grid pages have no rows, the others show nothing but rows
        lists.rows.iter().filter_map(|row| row.song).chain(grid).filter(move |&id| !lib.song(id).broken)
    }

    /// The album of an album page, as a number into `lists.albums`.
    pub fn album(&self, catalog: &Catalog) -> Option<usize> {
        let Page::Album { title, artist } = &self.page else { return None };
        let lib = catalog.songs();
        self.lists.albums.list.iter().position(|a| lib.text(a.title) == title && lib.text(a.artist) == artist)
    }

    /// Makes the lists again if the library, the page, the search or the order changed.
    pub fn refresh(&mut self, catalog: &Catalog, history_changes: u32) {
        let key = (
            catalog.version,
            history_changes,
            self.page.clone(),
            self.search.clone(),
            self.by_year,
            self.sort.0 as u8,
            self.sort.1,
        );
        if self.lists.key.as_ref() == Some(&key) {
            return;
        }
        let lib = catalog.songs();
        let mut albums = Albums::new(lib);
        self.lists.artists = albums.artists(lib);
        if self.by_year {
            albums.sort_by_year();
            self.lists.artists = albums.artists(lib);
        }
        self.lists.albums = albums;
        if self.artist.is_empty() {
            self.artist = self.lists.artists.first().map_or(String::new(), |a| lib.text(a.name).to_string());
        }
        self.lists.rows = self.rows(catalog);
        self.lists.key = Some(key);
        self.selected = self.selected.filter(|&i| i < self.lists.rows.len());
    }

    fn rows(&self, catalog: &Catalog) -> Vec<Row> {
        let lib = catalog.songs();
        let plain = |ids: Vec<SongId>| ids.into_iter().map(|id| Row { song: Some(id), entry: 0 }).collect();
        if self.searching() {
            let mut ids: Vec<SongId> = lib.ids().collect();
            Search::new(&self.search).filter(lib, &mut ids);
            sort(lib, &mut ids, self.sort.0, self.sort.1);
            return plain(ids);
        }
        match &self.page {
            Page::Songs => {
                let mut ids: Vec<SongId> = lib.ids().collect();
                sort(lib, &mut ids, self.sort.0, self.sort.1);
                plain(ids)
            }
            Page::Album { .. } => self.album(catalog).map_or(Vec::new(), |a| plain(self.lists.albums.songs_of(a).to_vec())),
            Page::Favourites => {
                let mut ids = catalog.history.favourites(lib);
                sort(lib, &mut ids, SortBy::Title, false);
                plain(ids)
            }
            Page::Recent => plain(catalog.history.recent(lib)),
            Page::MostPlayed => plain(catalog.history.most_played(lib)),
            Page::Playlist(name) => catalog.playlists.iter().find(|p| &p.name == name).map_or(Vec::new(), |p| {
                p.entries.iter().enumerate().map(|(entry, e)| Row { song: lib.find(&e.path), entry }).collect()
            }),
            Page::Albums | Page::Artists => Vec::new(),
        }
    }
}
