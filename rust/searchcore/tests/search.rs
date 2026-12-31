//! Scan and search over an in-memory folder tree.

use searchcore::{search, Entry, Finder, Folders, Index, Limits, Query, Target};
use std::collections::BTreeMap;

struct Tree(BTreeMap<String, Vec<(String, bool)>>, Vec<String>);

impl Tree {
    fn new(paths: &[&str]) -> Self {
        let mut dirs: BTreeMap<String, Vec<(String, bool)>> = BTreeMap::new();
        for p in paths {
            let folder = p.ends_with('/');
            let (dir, name) = p.trim_end_matches('/').rsplit_once('/').unwrap();
            dirs.entry(dir.into()).or_default().push((name.into(), folder));
        }
        Tree(dirs, Vec::new())
    }
}

impl Folders for Tree {
    fn list(&mut self, path: &str, entry: &mut dyn FnMut(&str, bool)) {
        self.1.push(path.into());
        for (name, folder) in self.0.get(path).into_iter().flatten() {
            entry(name, *folder);
        }
    }
}

fn scan(tree: &mut Tree, limits: Limits) -> Index {
    let mut index = Index::new("/home/meo/", limits);
    while index.step(tree, 1) {}
    index
}

fn entry(name: &str, words: &str, setting: bool) -> Entry {
    Entry {
        name: name.into(),
        words: words.into(),
        setting,
    }
}

fn paths(query: &str, index: &Index) -> Vec<String> {
    search(&Query::new(query), &[], index, 8)
        .into_iter()
        .map(|h| match h.target {
            Target::File { path, .. } => path,
            Target::Entry(_) => unreachable!(),
        })
        .collect()
}

#[test]
fn scans_level_by_level_and_skips_hidden() {
    let mut tree = Tree::new(&[
        "/home/meo/Documents/",
        "/home/meo/.ssh/",
        "/home/meo/.ssh/note_key",
        "/home/meo/Documents/work/",
        "/home/meo/Documents/work/note.md",
        "/home/meo/note.txt",
    ]);
    let index = scan(&mut tree, Limits::default());
    assert_eq!(tree.1, ["/home/meo", "/home/meo/Documents", "/home/meo/Documents/work"]);
    assert_eq!(
        paths("note", &index),
        ["/home/meo/note.txt", "/home/meo/Documents/work/note.md"]
    );
    assert!(!index.truncated());
}

#[test]
fn limits_bound_the_index() {
    let mut tree = Tree::new(&["/home/meo/a/", "/home/meo/bb", "/home/meo/a/c/", "/home/meo/a/c/deep"]);
    let few = scan(
        &mut tree,
        Limits {
            entries: 2,
            ..Limits::default()
        },
    );
    assert_eq!((few.len(), few.truncated()), (2, true));
    let short = scan(
        &mut tree,
        Limits {
            name_bytes: 3,
            ..Limits::default()
        },
    );
    assert_eq!((short.len(), short.truncated()), (2, true));
    let shallow = scan(
        &mut tree,
        Limits {
            depth: 2,
            ..Limits::default()
        },
    );
    assert!(paths("deep", &shallow).is_empty());
}

#[test]
fn a_root_of_slash_and_an_empty_query() {
    let mut tree = Tree::new(&["/x"]);
    let mut index = Index::new("/", Limits::default());
    tree.0.insert("/".into(), vec![("x".into(), false)]);
    while index.step(&mut tree, 8) {}
    assert_eq!(paths("x", &index), ["/x"]);
    assert!(paths("", &index).is_empty());
}

#[test]
fn apps_then_settings_then_files_and_files_keep_room() {
    let names: Vec<String> = (0..10).map(|i| format!("/home/meo/term-{i}.md")).collect();
    let mut tree = Tree::new(&names.iter().map(String::as_str).collect::<Vec<_>>());
    let index = scan(&mut tree, Limits::default());
    let mut entries = vec![
        entry("Appearance", "terminal theme", true),
        entry("Terminal", "shell", false),
    ];
    let hits = search(&Query::new("term"), &entries, &index, 8);
    let shown: Vec<&str> = hits.iter().map(|h| h.name.as_str()).take(3).collect();
    assert_eq!(shown, ["Terminal", "Appearance", "term-0.md"]);
    assert_eq!(hits.len(), 8);
    entries.extend((0..20).map(|i| entry(&format!("Term {i}"), "", false)));
    let hits = search(&Query::new("term"), &entries, &index, 8);
    assert_eq!(
        hits.iter().filter(|h| matches!(h.target, Target::File { .. })).count(),
        4
    );
}

#[test]
fn places_use_a_tilde_for_the_home_folder() {
    use searchcore::present::place;
    assert_eq!(place("/home/meo/a.txt", "/home/meo"), "~");
    assert_eq!(place("/home/meo/Documents/a.txt", "/home/meo/"), "~/Documents");
    assert_eq!(place("/home/senna/a.txt", "/home/meo"), "/home/senna");
    assert_eq!(place("/a.txt", "/home/meo"), "/");
    assert_eq!(place("/root/a.txt", ""), "/root");
}

#[test]
fn window_height_and_group_lines() {
    use searchcore::present::{height, split_above};
    let entries = [entry("Terminal", "", false), entry("Updates", "", true)];
    let hit = |target| searchcore::Hit { name: "x".into(), target };
    let hits = [
        hit(Target::Entry(0)),
        hit(Target::Entry(1)),
        hit(Target::File { path: "/a".into(), folder: false }),
        hit(Target::File { path: "/b".into(), folder: false }),
    ];
    let lines: Vec<bool> = (0..4).map(|i| split_above(&hits, &entries, i)).collect();
    assert_eq!(lines, [false, true, true, false]);
    // as drawn in the design: the field alone, "No results", and rows with two group lines
    assert_eq!(height(&[], &entries, false), 30);
    assert_eq!(height(&[], &entries, true), 58);
    assert_eq!(height(&hits, &entries, false), 30 + 4 + 4 * 24 + 2 * 9);
}

fn find(tree: &mut Tree, query: &str, limits: Limits, max: usize) -> (Vec<String>, bool) {
    let mut finder = Finder::new("/h", Query::new(query), limits, max);
    let mut found = Vec::new();
    while finder.step(tree, &mut |path| found.push(path.to_string())) {}
    (found, finder.more())
}

fn nested() -> Tree {
    Tree::new(&[
        "/h/note.txt",
        "/h/a/",
        "/h/b/",
        "/h/.c/",
        "/h/.c/note-hidden",
        "/h/a/deep/",
        "/h/a/deep/Nöte 2.txt",
        "/h/a/deep/other",
        "/h/b/note.txt",
        "/h/b/notes/",
    ])
}

#[test]
fn finder_gives_matches_below_the_root_level_by_level() {
    let (found, more) = find(&mut nested(), "note", Limits::default(), 100);
    assert_eq!(found, ["/h/b/note.txt", "/h/b/notes", "/h/a/deep/Nöte 2.txt"]);
    assert!(!more);
    let (found, _) = find(&mut nested(), "note", Limits { hidden: true, ..Limits::default() }, 100);
    assert!(found.contains(&"/h/.c/note-hidden".to_string()));
}

#[test]
fn finder_stops_at_its_limit_and_says_so() {
    let (found, more) = find(&mut nested(), "note", Limits::default(), 2);
    assert_eq!(found.len(), 2);
    assert!(more);
    let (found, more) = find(&mut nested(), "note", Limits::default(), 3);
    assert_eq!(found.len(), 3);
    assert!(!more);
    let (_, more) = find(&mut nested(), "note", Limits { entries: 4, ..Limits::default() }, 100);
    assert!(more);
}

#[test]
fn finder_lists_one_folder_a_step_so_it_can_stop_between_them() {
    let mut tree = nested();
    let mut finder = Finder::new("/h", Query::new("note"), Limits::default(), 100);
    assert!(finder.step(&mut tree, &mut |_| {}));
    assert!(finder.step(&mut tree, &mut |_| {}));
    drop(finder);
    assert_eq!(tree.1, ["/h", "/h/a"]);
}
