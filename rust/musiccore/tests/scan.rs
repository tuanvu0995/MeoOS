//! The scan over a pretended disk.
use std::collections::{BTreeMap, BTreeSet};

use musiccore::library::{Details, Library, Stamp};
use musiccore::scan::{Disk, Entry, Scan};

#[derive(Default)]
struct Pretend {
    files: BTreeMap<String, Stamp>,
    unreadable: BTreeSet<String>,
    broken: BTreeSet<String>,
    read: Vec<String>,
    pictures: Vec<Option<String>>,
    note: Option<String>,
}

impl Disk for Pretend {
    fn list(&mut self, folder: &str, each: &mut dyn FnMut(&str, Entry)) -> bool {
        if self.unreadable.contains(folder) {
            return false;
        }
        let mut folders = BTreeSet::new();
        for (path, stamp) in &self.files {
            let Some(rest) = path.strip_prefix(folder).and_then(|r| r.strip_prefix('/')) else {
                continue;
            };
            match rest.split_once('/') {
                Some((f, _)) => {
                    folders.insert(f.to_string());
                }
                None if rest.eq_ignore_ascii_case("cover.png") => each(rest, Entry::Picture(0)),
                None if rest.eq_ignore_ascii_case("folder.jpg") => each(rest, Entry::Picture(1)),
                None => each(rest, Entry::File(*stamp)),
            }
        }
        folders.iter().for_each(|f| each(f, Entry::Folder));
        true
    }
    fn reading(&mut self, path: &str) {
        self.note = Some(path.to_string());
    }
    fn details(&mut self, path: &str, picture: Option<&str>) -> Option<Details> {
        self.read.push(path.to_string());
        self.pictures.push(picture.map(String::from));
        (!self.broken.contains(path)).then(|| Details {
            title: format!("T {path}"),
            ..Details::default()
        })
    }
}

fn disk(paths: &[&str]) -> Pretend {
    let files = paths
        .iter()
        .map(|p| (p.to_string(), Stamp { size: 1, modified: 1 }))
        .collect();
    Pretend {
        files,
        ..Pretend::default()
    }
}

fn scan(d: &mut Pretend, lib: Library, crashed: Option<&str>, all: bool) -> Library {
    d.read.clear();
    let mut s = Scan::new(lib, &["/m"], crashed, all);
    while s.step(d) {}
    s.finish()
}

fn paths(lib: &Library) -> Vec<String> {
    lib.ids().map(|id| lib.path(id)).collect()
}

#[test]
fn finds_songs_and_covers() {
    let mut d = disk(&[
        "/m/b/2.MP3",
        "/m/b/1.flac",
        "/m/a.opus",
        "/m/b/Folder.JPG",
        "/m/b/cover.png",
        "/m/x.txt",
        "/m/.t/h.mp3",
        "/m/._a.mp3",
        "/n/a.mp3",
    ]);
    let lib = scan(&mut d, Library::new(), None, false);
    assert_eq!(paths(&lib), ["/m/a.opus", "/m/b/1.flac", "/m/b/2.MP3"]);
    assert_eq!(
        d.pictures,
        [None, Some("/m/b/cover.png".into()), Some("/m/b/cover.png".into())]
    );
}

#[test]
fn reads_only_what_changed() {
    let mut d = disk(&["/m/a.mp3", "/m/b.mp3", "/m/c.mp3"]);
    let lib = scan(&mut d, Library::new(), None, false);
    let lib = scan(&mut d, lib, None, false);
    assert!(d.read.is_empty());
    d.files.get_mut("/m/b.mp3").unwrap().modified = 2;
    d.files.remove("/m/a.mp3");
    d.files.insert("/m/d.mp3".into(), Stamp::default());
    let lib = scan(&mut d, lib, None, false);
    assert_eq!(d.read, ["/m/b.mp3", "/m/d.mp3"]);
    assert_eq!(paths(&lib), ["/m/b.mp3", "/m/c.mp3", "/m/d.mp3"]);
    scan(&mut d, lib, None, true);
    assert_eq!(d.read.len(), 3);
}

#[test]
fn a_folder_that_fails_keeps_its_songs() {
    let mut d = disk(&["/m/a/1.mp3", "/m/b/1.mp3"]);
    let lib = scan(&mut d, Library::new(), None, false);
    d.unreadable.insert("/m/a".into());
    d.files.clear();
    d.files.insert("/m/a/x".into(), Stamp::default());
    assert_eq!(paths(&scan(&mut d, lib, None, false)), ["/m/a/1.mp3"]);
}

#[test]
fn a_file_that_ended_the_scanner_is_skipped_until_it_changes() {
    let mut d = disk(&["/m/a.mp3", "/m/bad.mp3", "/m/c.mp3"]);
    let mut s = Scan::new(Library::new(), &["/m"], None, false);
    while d.note.as_deref() != Some("/m/bad.mp3") {
        assert!(s.step(&mut d));
    }
    // the program ends here; it had saved what it knew
    let (saved, _) = Library::load(s.library().save().as_bytes());
    let note = d.note.take();
    let lib = scan(&mut d, saved, note.as_deref(), false);
    assert!(!d.read.contains(&"/m/bad.mp3".into()));
    assert!(lib.song(lib.find("/m/bad.mp3").unwrap()).broken);
    let lib = scan(&mut d, lib, None, false);
    assert!(d.read.is_empty());
    d.files.get_mut("/m/bad.mp3").unwrap().size = 2;
    let lib = scan(&mut d, lib, None, false);
    assert_eq!(d.read, ["/m/bad.mp3"]);
    assert!(!lib.song(lib.find("/m/bad.mp3").unwrap()).broken);
}

#[test]
fn damaged_files_are_listed_as_broken() {
    let mut d = disk(&["/m/a.mp3"]);
    d.broken.insert("/m/a.mp3".into());
    let lib = scan(&mut d, Library::new(), None, false);
    let song = lib.song(lib.find("/m/a.mp3").unwrap());
    assert_eq!((song.broken, lib.text(song.title)), (true, "a"));
}

#[test]
fn roots_inside_each_other_are_scanned_once() {
    let mut d = disk(&["/m/a/1.mp3"]);
    let mut s = Scan::new(Library::new(), &["/m/a", "/m", "/m/", "/m/a"], None, false);
    while s.step(&mut d) {}
    assert_eq!((d.read.len(), s.found), (1, 1));
}

#[test]
fn a_scan_keeps_the_loose_song() {
    let mut d = disk(&["/m/a.mp3"]);
    let mut scan = Scan::new(Library::new(), &["/m"], None, false);
    let id = scan.set_loose("/away/x.mp3", Stamp::default(), &Details::default()).unwrap();
    while scan.step(&mut d) {}
    let lib = scan.finish();
    assert_eq!((lib.len(), lib.path(id).as_str()), (1, "/away/x.mp3"));
}
