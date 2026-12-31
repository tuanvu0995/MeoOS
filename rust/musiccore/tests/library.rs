//! Library, index file, views, search and history.
use musiccore::history::{counts_as_played, History};
use musiccore::library::{Details, Library, SongId, Stamp};
use musiccore::views::{sort, Albums, Search, SortBy};

fn song(title: &str, artist: &str, album: &str, track: u16) -> Details {
    let s = String::from;
    Details {
        title: s(title),
        artist: s(artist),
        album: s(album),
        track,
        duration_ms: 1000,
        ..Details::default()
    }
}

fn library() -> Library {
    let mut lib = Library::new();
    let stamp = Stamp { size: 5, modified: 7 };
    let various = Details {
        compilation: true,
        year: 2001,
        ..song("Bún chả", "Nora Vale", "Hits", 2)
    };
    let various2 = Details {
        compilation: true,
        disc: 2,
        ..song("Zoo", "Âu Lạc", "Hits", 1)
    };
    for (path, d) in [
        ("/m/a/2.mp3", song("Kites", "Mai Harbour", "Paper Boats", 2)),
        ("/m/a/1.mp3", song("Đêm trắng", "Mai Harbour", "Paper Boats", 1)),
        ("/m/h/9.mp3", various2),
        ("/m/h/8.mp3", various),
        ("/m/o/1.mp3", song("Orbit", "Orbit Kiosk", "Paper Boats", 1)),
        ("/m/Loose Song.mp3", song("", "", "", 0)),
        ("/top.mp3", song("Tab\tin title", "a\\b", "", 0)),
    ] {
        lib.add(path, stamp, &d).unwrap();
    }
    lib
}

fn titles(lib: &Library, ids: &[SongId]) -> Vec<String> {
    ids.iter().map(|&id| lib.text(lib.song(id).title).to_string()).collect()
}

#[test]
fn songs_are_found_by_path_and_replaced() {
    let mut lib = library();
    let id = lib.find("/m/a/1.mp3").unwrap();
    assert_eq!(lib.path(id), "/m/a/1.mp3");
    assert_eq!(
        lib.add("/m/a/1.mp3", Stamp::default(), &song("New", "", "", 0)),
        Some(id)
    );
    assert_eq!((lib.len(), lib.text(lib.song(id).title)), (7, "New"));
    assert_eq!(titles(&lib, &[lib.find("/m/Loose Song.mp3").unwrap()]), ["Loose Song"]);
    assert!(lib.find("/m/a").is_none() && lib.find("").is_none());
    assert!(lib.add("no/root.mp3", Stamp::default(), &song("", "", "", 0)).is_none());
    assert!(lib
        .add(
            &format!("/{}", "x".repeat(5000)),
            Stamp::default(),
            &song("", "", "", 0)
        )
        .is_none());
}

#[test]
fn the_index_brings_everything_back() {
    let lib = library();
    let file = lib.save();
    let (again, whole) = Library::load(file.as_bytes());
    assert!(whole);
    assert_eq!(again.len(), lib.len());
    for id in lib.ids() {
        assert_eq!((again.path(id), again.details(id)), (lib.path(id), lib.details(id)));
        assert_eq!(again.song(id).stamp, lib.song(id).stamp);
    }
    // cut anywhere: no panic, and never taken for whole
    for end in 0..file.len() - 1 {
        assert!(!Library::load(&file.as_bytes()[..end]).1, "cut at {end}");
    }
}

#[test]
fn damaged_state_files_do_not_panic() {
    let mut history = History::default();
    history.played("/m/a/1.mp3", 5);
    let files = [library().save(), history.save()];
    let mut r = 88172645463325252u64;
    for round in 0..20_000 {
        let mut data = files[round % 2].clone().into_bytes();
        for _ in 0..4 {
            r ^= r << 13;
            r ^= r >> 7;
            r ^= r << 17;
            let at = (r >> 8) as usize % data.len();
            data[at] = b"\t\n\\9-/\xff\x00"[(r % 8) as usize];
        }
        let lib = Library::load(&data).0;
        Albums::new(&lib);
        History::load(&data);
        musiccore::session::Session::load(&data, &lib, 1);
    }
}

#[test]
fn albums_and_artists() {
    let lib = library();
    let mut albums = Albums::new(&lib);
    let names: Vec<_> = albums
        .list
        .iter()
        .map(|a| (lib.text(a.title), lib.text(a.artist)))
        .collect();
    // one name by two artists is two albums, a compilation is one; loose songs come last
    assert_eq!(
        names,
        [
            ("Hits", ""),
            ("Paper Boats", "Mai Harbour"),
            ("Paper Boats", "Orbit Kiosk"),
            ("", "")
        ]
    );
    assert_eq!(titles(&lib, albums.songs_of(0)), ["Bún chả", "Zoo"]);
    assert_eq!(titles(&lib, albums.songs_of(1)), ["Đêm trắng", "Kites"]);
    assert_eq!((albums.list[0].year, albums.list[1].duration_ms), (2001, 2000));
    let artists: Vec<_> = albums
        .artists(&lib)
        .iter()
        .map(|a| (lib.text(a.name).to_string(), a.albums.len()))
        .collect();
    assert_eq!(
        artists,
        [("Mai Harbour".into(), 1), ("Orbit Kiosk".into(), 1), (String::new(), 2)]
    );
    albums.sort_by_year();
    assert_eq!(albums.songs_of(0).len(), 2);
}

#[test]
fn sorting_ignores_accents_and_puts_missing_names_last() {
    let lib = library();
    let mut ids: Vec<_> = lib.ids().collect();
    sort(&lib, &mut ids, SortBy::Title, false);
    assert_eq!(
        titles(&lib, &ids),
        [
            "Bún chả",
            "Đêm trắng",
            "Kites",
            "Loose Song",
            "Orbit",
            "Tab\tin title",
            "Zoo"
        ]
    );
    sort(&lib, &mut ids, SortBy::Artist, false);
    assert_eq!(titles(&lib, &ids)[..3], ["Tab\tin title", "Zoo", "Đêm trắng"]);
    assert_eq!(titles(&lib, &ids)[6], "Loose Song");
    sort(&lib, &mut ids, SortBy::Title, true);
    assert_eq!(titles(&lib, &ids)[0], "Zoo");
}

#[test]
fn search_needs_every_word_and_no_accents() {
    let lib = library();
    let find = |text: &str| {
        let mut ids: Vec<_> = lib.ids().collect();
        Search::new(text).filter(&lib, &mut ids);
        titles(&lib, &ids)
    };
    assert_eq!(find("dem trang"), ["Đêm trắng"]);
    assert_eq!(find("BOATS mai"), ["Kites", "Đêm trắng"]);
    assert_eq!(find("au lac"), ["Zoo"]);
    assert!(find("boats zoo").is_empty());
    assert_eq!(find("  ").len(), 7);
}

#[test]
fn history_lists() {
    let lib = library();
    let mut h = History::default();
    h.set_favourite("/m/a/1.mp3", true);
    for (path, now) in [
        ("/m/a/1.mp3", 10),
        ("/m/a/2.mp3", 20),
        ("/m/a/1.mp3", 30),
        ("/m/o/1.mp3", 40),
        ("/gone.mp3", 50),
    ] {
        h.played(path, now);
    }
    let (h, whole) = History::load(h.save().as_bytes());
    assert!(whole);
    assert_eq!(titles(&lib, &h.favourites(&lib)), ["Đêm trắng"]);
    assert_eq!(titles(&lib, &h.recent(&lib)), ["Orbit", "Đêm trắng", "Kites"]);
    assert_eq!(titles(&lib, &h.most_played(&lib)), ["Đêm trắng", "Orbit", "Kites"]);
    // the counts of a song that is away now are kept
    assert_eq!(h.get("/gone.mp3").plays, 1);
    assert!(counts_as_played(60_000, 120_000) && !counts_as_played(59_999, 120_000));
    assert!(counts_as_played(240_000, 3_600_000) && !counts_as_played(0, 0));
}

#[test]
fn a_loose_song_is_played_but_is_not_in_the_library() {
    let mut lib = library();
    let (len, index) = (lib.len(), lib.save());
    let stamp = Stamp { size: 9, modified: 0 };
    let id = lib.set_loose("/away/x.mp3", stamp, &song("Away", "Nobody", "Elsewhere", 1)).unwrap();
    assert_eq!(id, SongId::LOOSE);
    assert_eq!((lib.path(id).as_str(), lib.text(lib.song(id).title)), ("/away/x.mp3", "Away"));
    assert_eq!((lib.len(), lib.ids().count()), (len, len));
    assert!(lib.find("/away/x.mp3").is_none());
    assert_eq!(lib.save(), index);
    assert!(lib.set_loose("relative.mp3", stamp, &Details::default()).is_none());

    // the next one takes its place
    lib.set_loose("/away/y.mp3", stamp, &Details::default()).unwrap();
    assert_eq!((lib.path(id).as_str(), lib.text(lib.song(id).title)), ("/away/y.mp3", "y"));
}

#[test]
fn a_session_of_a_loose_song_is_dropped() {
    let mut lib = library();
    let id = lib.set_loose("/away/x.mp3", Stamp::default(), &Details::default()).unwrap();
    let mut session = musiccore::session::Session::new(1);
    session.queue.play(&[id], Some(0));
    session.position_ms = 4000;
    session.volume = 30;
    let text = session.save(&lib);
    let read = musiccore::session::Session::load(text.as_bytes(), &library(), 1);
    assert!(read.queue.current().is_none() && read.queue.upcoming().len() == 0);
    assert_eq!((read.position_ms, read.volume), (0, 30));
}
