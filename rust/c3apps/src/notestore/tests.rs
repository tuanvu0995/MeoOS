//! Host tests for the note store, over a file system kept in memory (run by tools/test-notes.sh).
//! `MemFs` follows the rules of the VFS that matter here: the name and path limits, rename replacing a
//! file, and remove refusing a directory that is not empty. It can be told to fail renames and removes.

use super::*;
use alloc::rc::Rc;
use alloc::vec;
use core::cell::{Cell, RefCell};
use std::collections::BTreeMap;

const ROOT: &str = "/home/u/Notes";

/// `None` is a directory, `Some` a file.
#[derive(Default)]
struct MemFs {
    nodes: RefCell<BTreeMap<String, Option<Vec<u8>>>>,
    fail_rename: Cell<bool>,
    fail_remove: Cell<bool>,
}

impl MemFs {
    fn check(&self, path: &str) -> Result<()> {
        if path.len() > PATH_MAX || path.split('/').any(|c| c.len() > NAME_MAX) {
            return Err(Error::PathTooLong);
        }
        let parent = &path[..path.rfind('/').unwrap_or(0)];
        match self.nodes.borrow().get(parent) {
            Some(None) => Ok(()),
            _ => Err(Error::NotFound),
        }
    }
    fn children(&self, dir: &str) -> Vec<String> {
        let prefix = format!("{dir}/");
        self.nodes.borrow().keys().filter(|k| k.starts_with(&prefix)).cloned().collect()
    }
}

// The store owns its file system; tests keep a second handle to look at the files and to inject failures.
impl Storage for Rc<MemFs> {
    fn read(&self, path: &str, max: usize) -> Result<Vec<u8>> {
        match self.nodes.borrow().get(path) {
            Some(Some(data)) => Ok(data[..data.len().min(max)].to_vec()),
            Some(None) => Err(Error::Io(-21)),
            None => Err(Error::NotFound),
        }
    }
    fn write(&self, path: &str, data: &[u8]) -> Result<()> {
        self.check(path)?;
        self.nodes.borrow_mut().insert(String::from(path), Some(data.to_vec()));
        Ok(())
    }
    fn rename(&self, from: &str, to: &str) -> Result<()> {
        if self.fail_rename.get() {
            return Err(Error::Io(-5));
        }
        self.check(to)?;
        let moved = self.children(from);
        let mut nodes = self.nodes.borrow_mut();
        let node = nodes.remove(from).ok_or(Error::NotFound)?;
        nodes.insert(String::from(to), node);
        for old in moved {
            let node = nodes.remove(&old).ok_or(Error::NotFound)?;
            nodes.insert(format!("{to}{}", &old[from.len()..]), node);
        }
        Ok(())
    }
    fn remove(&self, path: &str) -> Result<()> {
        if self.fail_remove.get() {
            return Err(Error::Io(-5));
        }
        if !self.children(path).is_empty() {
            return Err(Error::NotEmpty);
        }
        self.nodes.borrow_mut().remove(path).map(|_| ()).ok_or(Error::NotFound)
    }
    fn read_dir(&self, path: &str) -> Result<Vec<DirEntry>> {
        if !matches!(self.nodes.borrow().get(path), Some(None)) {
            return Err(Error::NotFound);
        }
        let nodes = self.nodes.borrow();
        let direct = self.children(path).into_iter().filter(|k| !k[path.len() + 1..].contains('/'));
        Ok(direct
            .map(|k| DirEntry {
                name: String::from(&k[path.len() + 1..]),
                size: nodes[&k].as_ref().map_or(0, |d| d.len() as u32),
                is_dir: nodes[&k].is_none(),
            })
            .collect())
    }
    fn create_dir(&self, path: &str) -> Result<()> {
        self.check(path)?;
        if self.nodes.borrow().contains_key(path) {
            return Err(Error::Exists);
        }
        self.nodes.borrow_mut().insert(String::from(path), None);
        Ok(())
    }
    fn stat(&self, path: &str) -> Option<(u32, bool)> {
        self.nodes.borrow().get(path).map(|n| (n.as_ref().map_or(0, |d| d.len() as u32), n.is_none()))
    }
}

fn disk() -> Rc<MemFs> {
    let fs = Rc::new(MemFs::default());
    for dir in ["", "/home", "/home/u"] {
        fs.nodes.borrow_mut().insert(String::from(dir), None);
    }
    fs
}

fn store_at(root: &str) -> (Rc<MemFs>, Store<Rc<MemFs>>) {
    let fs = disk();
    let store = Store::open(fs.clone(), root).unwrap();
    (fs, store)
}

fn store() -> (Rc<MemFs>, Store<Rc<MemFs>>) {
    store_at(ROOT)
}

fn p(rel: &str) -> String {
    format!("{ROOT}/{rel}")
}

fn content(fs: &MemFs, rel: &str) -> Option<String> {
    fs.nodes.borrow().get(&p(rel)).and_then(|n| n.clone()).map(|d| String::from_utf8(d).unwrap())
}

/// Every path under the store root, relative to it.
fn tree(fs: &MemFs) -> Vec<String> {
    fs.children(ROOT).iter().map(|k| String::from(&k[ROOT.len() + 1..])).collect()
}

fn titles(entries: &[Entry]) -> Vec<&str> {
    entries.iter().map(|e| e.title.as_str()).collect()
}

// ---- titles and file names ----

#[test]
fn title_with_and_without_heading_marks() {
    assert_eq!(title_of("# Shopping\nmilk"), "Shopping");
    assert_eq!(title_of("Shopping\nmilk"), "Shopping");
    assert_eq!(title_of("\n\n  ###   Plan B  \nx"), "Plan B");
    assert_eq!(title_of("#\n##\nReal title"), "Real title");
    assert_eq!(title_of("C# notes"), "C# notes");
    assert_eq!(title_of(""), "");
    assert_eq!(title_of("\n  \n"), "");
}

#[test]
fn preview_is_the_first_text_after_the_title() {
    assert_eq!(title_and_preview("# T\n\n## milk and eggs\nmore"), ("T", "milk and eggs"));
    assert_eq!(title_and_preview("only a title"), ("only a title", ""));
    let long = format!("T\n{}", "é".repeat(100));
    let (_, preview) = title_and_preview(&long);
    assert_eq!(preview.len(), PREVIEW_MAX); // 30 two-byte characters, cut on a boundary
    let odd = format!("T\na{}", "é".repeat(100));
    assert_eq!(title_and_preview(&odd).1.len(), PREVIEW_MAX - 1);
}

#[test]
fn file_stem_strips_invalid_characters() {
    assert_eq!(file_stem("a/b\\c:d*e?f\"g<h>i|j"), "abcdefghij");
    assert_eq!(file_stem("tab\there\u{7}"), "tabhere");
    assert_eq!(file_stem("  ..  .hidden"), "hidden");
    assert_eq!(file_stem("trailing   "), "trailing");
    assert_eq!(file_stem("v1.2 notes"), "v1.2 notes");
}

#[test]
fn file_stem_falls_back_to_untitled() {
    assert_eq!(file_stem(""), "Untitled");
    assert_eq!(file_stem(" . / : "), "Untitled");
}

#[test]
fn file_stem_cuts_long_titles_on_a_character_boundary() {
    assert_eq!(file_stem(&"x".repeat(100)), "x".repeat(STEM_MAX));
    // Vietnamese test data: "ờ" is 3 bytes, so 40 bytes would end inside the 14th character.
    let stem = file_stem(&"ờ".repeat(30));
    assert_eq!(stem, "ờ".repeat(13));
    assert_eq!(stem.len(), 39);
    // A cut that ends on a space does not leave the space.
    assert_eq!(file_stem(&format!("{} tail", "y".repeat(STEM_MAX - 1))), "y".repeat(STEM_MAX - 1));
}

#[test]
fn name_clashes_get_a_number() {
    let (fs, s) = store();
    assert_eq!(s.create("", "# Idea\none").unwrap(), p("Idea.md"));
    assert_eq!(s.create("", "# Idea\ntwo").unwrap(), p("Idea 2.md"));
    assert_eq!(s.create("", "Idea").unwrap(), p("Idea 3.md"));
    assert_eq!(s.create("", "").unwrap(), p("Untitled.md"));
    assert_eq!(s.create("", "\n").unwrap(), p("Untitled 2.md"));
    assert_eq!(content(&fs, "Idea 2.md").unwrap(), "# Idea\ntwo");
}

// ---- saving ----

#[test]
fn save_renames_the_file_when_the_title_changes() {
    let (fs, s) = store();
    let path = s.create("", "# Draft\nbody").unwrap();
    assert_eq!(s.save(&path, "# Draft\nmore body").unwrap(), path);
    let renamed = s.save(&path, "# Final report\nbody").unwrap();
    assert_eq!(renamed, p("Final report.md"));
    assert_eq!(content(&fs, "Draft.md"), None);
    assert_eq!(content(&fs, "Final report.md").unwrap(), "# Final report\nbody");
}

#[test]
fn save_rename_follows_the_clash_rule_and_keeps_numbered_names() {
    let (_, s) = store();
    s.create("", "Plan").unwrap();
    let second = s.create("", "Plan").unwrap();
    // "Plan 2.md" already matches the title "Plan": no rename back and forth.
    assert_eq!(s.save(&second, "Plan\nedited").unwrap(), second);
    let other = s.create("", "Other").unwrap();
    assert_eq!(s.save(&other, "Plan").unwrap(), p("Plan 3.md"));
    // A title that only starts like the file name is a different title.
    assert_eq!(s.save(&second, "Plan 2 b").unwrap(), p("Plan 2 b.md"));
}

#[test]
fn save_skips_a_name_taken_by_a_directory() {
    let (fs, s) = store();
    let path = s.create("", "Old title").unwrap();
    // The clash rule looks at anything of that name, not only at notes.
    fs.create_dir(&p("New title.md")).unwrap();
    assert_eq!(s.save(&path, "New title").unwrap(), p("New title 2.md"));
    assert_eq!(content(&fs, "New title 2.md").unwrap(), "New title");
}

#[test]
fn safe_save_leaves_no_temporary_files() {
    let (fs, s) = store();
    s.create_folder("Work").unwrap();
    let a = s.create("", "A").unwrap();
    s.save(&a, "A\nagain").unwrap();
    s.save(&a, "B").unwrap();
    s.create("Work", "C").unwrap();
    s.save(&p("Sticky/sticky-01.md"), "sticky").unwrap();
    assert_eq!(tree(&fs), vec![".trash", "B.md", "Sticky", "Sticky/sticky-01.md", "Work", "Work/C.md"]);
}

#[test]
fn failure_between_write_and_rename_keeps_the_old_file() {
    let (fs, s) = store();
    let path = s.create("", "# Keep\nold content").unwrap();
    // The interruption: the temporary file is written, then nothing else works.
    fs.fail_rename.set(true);
    fs.fail_remove.set(true);
    assert_eq!(s.save(&path, "# Keep\nnew content"), Err(Error::Io(-5)));
    assert_eq!(content(&fs, "Keep.md").unwrap(), "# Keep\nold content");
    assert_eq!(content(&fs, ".Keep.md.tmp").unwrap(), "# Keep\nnew content");
    // The leftover is never listed, and the next open removes it.
    assert_eq!(titles(&s.list(None).unwrap()), vec!["Keep"]);
    fs.fail_rename.set(false);
    fs.fail_remove.set(false);
    let s = Store::open(fs.clone(), ROOT).unwrap();
    assert_eq!(tree(&fs), vec![".trash", "Keep.md", "Sticky"]);
    assert_eq!(s.load(&path).unwrap().text, "# Keep\nold content");
}

#[test]
fn a_failed_save_removes_its_temporary_file() {
    let (fs, s) = store();
    let path = s.create("", "Keep").unwrap();
    fs.fail_rename.set(true);
    assert!(s.save(&path, "Keep\nnew").is_err());
    assert_eq!(tree(&fs), vec![".trash", "Keep.md", "Sticky"]);
}

#[test]
fn open_removes_stale_temporary_files_everywhere() {
    let fs = disk();
    let s = Store::open(fs.clone(), ROOT).unwrap();
    s.create_folder("Work").unwrap();
    for rel in [".a.md.tmp", "Work/.b.md.tmp", "Sticky/.sticky-01.md.tmp", ".trash/.c.md.tmp"] {
        fs.write(&p(rel), b"half").unwrap();
    }
    fs.write(&p("Work/.keep"), b"not ours").unwrap();
    Store::open(fs.clone(), ROOT).unwrap();
    assert_eq!(tree(&fs), vec![".trash", "Sticky", "Work", "Work/.keep"]);
}

#[test]
fn open_creates_the_layout_and_accepts_a_trailing_slash() {
    let (fs, s) = store_at("/home/u/Notes/");
    assert_eq!(s.root(), ROOT);
    assert_eq!(tree(&fs), vec![".trash", "Sticky"]);
    assert_eq!(s.folders().unwrap(), vec!["Sticky"]);
    assert!(matches!(Store::open(disk(), "Notes"), Err(Error::InvalidName)));
    assert!(matches!(Store::open(disk(), "/nowhere/Notes"), Err(Error::NotFound)));
}

// ---- Sticky ----

#[test]
fn sticky_files_are_never_renamed() {
    let (fs, s) = store();
    let path = p("Sticky/sticky-07.md");
    assert_eq!(s.save(&path, "# Buy milk").unwrap(), path);
    assert_eq!(s.save(&path, "# Something else entirely").unwrap(), path);
    assert_eq!(content(&fs, "Sticky/sticky-07.md").unwrap(), "# Something else entirely");
    // The Notes side sees the same data.
    let list = s.list(Some(STICKY)).unwrap();
    assert_eq!((list[0].title.as_str(), list[0].name.as_str()), ("Something else entirely", "sticky-07.md"));
    assert_eq!(s.list(None).unwrap().len(), 1);
}

#[test]
fn sticky_is_reserved() {
    let (_, s) = store();
    let note = s.create("", "N").unwrap();
    let sticky = s.save(&p("Sticky/sticky-01.md"), "S").unwrap();
    assert_eq!(s.create(STICKY, "x"), Err(Error::Reserved));
    assert_eq!(s.move_note(&note, STICKY), Err(Error::Reserved));
    assert_eq!(s.move_note(&sticky, ""), Err(Error::Reserved));
    assert_eq!(s.create_folder(STICKY), Err(Error::Reserved));
    assert_eq!(s.rename_folder(STICKY, "Other"), Err(Error::Reserved));
    assert_eq!(s.delete_folder(STICKY), Err(Error::Reserved));
    s.create_folder("Work").unwrap();
    assert_eq!(s.rename_folder("Work", STICKY), Err(Error::Reserved));
}

#[test]
fn a_sticky_note_can_be_trashed_and_restored() {
    let (_, s) = store();
    let sticky = s.save(&p("Sticky/sticky-01.md"), "S").unwrap();
    let trashed = s.trash(&sticky).unwrap();
    assert_eq!(s.list_trash().unwrap()[0].folder, STICKY);
    assert_eq!(s.restore(&trashed).unwrap(), sticky);
}

// ---- trash ----

#[test]
fn trash_and_restore_to_the_original_folder() {
    let (fs, s) = store();
    s.create_folder("Work").unwrap();
    let note = s.create("Work", "# Report\nq3").unwrap();
    let root_note = s.create("", "Loose").unwrap();
    let trashed = s.trash(&note).unwrap();
    s.trash(&root_note).unwrap();
    assert_eq!(trashed, p(".trash/Report.md"));
    assert_eq!(content(&fs, ".trash/.Report.md.from").unwrap(), "Work/Report.md");
    assert_eq!(content(&fs, ".trash/.Loose.md.from").unwrap(), "Loose.md");
    assert!(s.list(None).unwrap().is_empty());
    let bin = s.list_trash().unwrap();
    assert_eq!(titles(&bin), vec!["Loose", "Report"]);
    assert_eq!((bin[0].folder.as_str(), bin[1].folder.as_str()), ("", "Work"));

    assert_eq!(s.restore(&trashed).unwrap(), note);
    assert_eq!(s.restore(&p(".trash/Loose.md")).unwrap(), root_note);
    assert_eq!(tree(&fs), vec![".trash", "Loose.md", "Sticky", "Work", "Work/Report.md"]);
}

#[test]
fn trash_names_clash_like_any_other() {
    let (fs, s) = store();
    s.create_folder("A").unwrap();
    s.create_folder("B").unwrap();
    let a = s.create("A", "Same").unwrap();
    let b = s.create("B", "Same").unwrap();
    assert_eq!(s.trash(&a).unwrap(), p(".trash/Same.md"));
    assert_eq!(s.trash(&b).unwrap(), p(".trash/Same 2.md"));
    assert_eq!(s.restore(&p(".trash/Same 2.md")).unwrap(), b);
    // Restoring into a folder where the name is taken again adds a number.
    s.create("A", "Same").unwrap();
    assert_eq!(s.restore(&p(".trash/Same.md")).unwrap(), p("A/Same 2.md"));
    assert_eq!(tree(&fs), vec![".trash", "A", "A/Same 2.md", "A/Same.md", "B", "B/Same.md", "Sticky"]);
}

#[test]
fn restore_goes_to_the_root_when_the_folder_is_gone() {
    let (fs, s) = store();
    s.create_folder("Work").unwrap();
    let note = s.create("Work", "Report").unwrap();
    let trashed = s.trash(&note).unwrap();
    s.delete_folder("Work").unwrap();
    assert_eq!(s.restore(&trashed).unwrap(), p("Report.md"));
    assert_eq!(tree(&fs), vec![".trash", "Report.md", "Sticky"]);
}

#[test]
fn a_stale_origin_file_does_not_move_a_root_note() {
    let (fs, s) = store();
    s.create_folder("Work").unwrap();
    fs.write(&p(".trash/.Loose.md.from"), b"Work/Loose.md").unwrap();
    let trashed = s.trash(&s.create("", "Loose").unwrap()).unwrap();
    assert_eq!(s.restore(&trashed).unwrap(), p("Loose.md"));
    // A damaged origin file is ignored as well.
    fs.write(&p(".trash/.Loose.md.from"), b"../../x.md").unwrap();
    fs.write(&p(".trash/Loose.md"), b"x").unwrap();
    assert_eq!(s.restore(&p(".trash/Loose.md")).unwrap(), p("Loose 2.md"));
}

#[test]
fn empty_trash_removes_everything_in_it() {
    let (fs, s) = store();
    s.create_folder("Work").unwrap();
    s.trash(&s.create("Work", "One").unwrap()).unwrap();
    s.trash(&s.create("", "Two").unwrap()).unwrap();
    let kept = s.create("", "Kept").unwrap();
    s.empty_trash().unwrap();
    assert!(s.list_trash().unwrap().is_empty());
    assert_eq!(tree(&fs), vec![".trash", "Kept.md", "Sticky", "Work"]);
    assert_eq!(s.load(&kept).unwrap().text, "Kept");
}

#[test]
fn trash_rejects_paths_that_are_not_notes() {
    let (_, s) = store();
    let trashed = s.trash(&s.create("", "N").unwrap()).unwrap();
    assert_eq!(s.trash(&trashed), Err(Error::Reserved));
    assert_eq!(s.save(&trashed, "x"), Err(Error::Reserved));
    assert_eq!(s.trash(&p("Missing.md")), Err(Error::NotFound));
    assert_eq!(s.restore(&p("N.md")), Err(Error::InvalidName));
    for bad in ["/etc/passwd", "/home/u/Notes", "/home/u/Notesx/a.md", "/home/u/Notes/../a.md"] {
        assert_eq!(s.trash(bad), Err(Error::InvalidName), "{bad}");
        assert!(matches!(s.load(bad), Err(Error::InvalidName)), "{bad}");
    }
    for bad in [".hidden.md", "a/b/c.md", "a.txt", ".md", "x.tmp"] {
        assert_eq!(s.save(&p(bad), "x"), Err(Error::InvalidName), "{bad}");
    }
}

// ---- folders ----

#[test]
fn folders_create_rename_and_list() {
    let (_, s) = store();
    assert_eq!(s.create_folder("work: 2026?").unwrap(), "work 2026");
    assert_eq!(s.create_folder("Archive").unwrap(), "Archive");
    assert_eq!(s.create_folder("Archive"), Err(Error::Exists));
    assert_eq!(s.create_folder(" ./"), Err(Error::InvalidName));
    assert_eq!(s.folders().unwrap(), vec!["Archive", "Sticky", "work 2026"]);

    let note = s.create("Archive", "Old").unwrap();
    assert_eq!(s.rename_folder("Archive", "Attic").unwrap(), "Attic");
    assert_eq!(s.rename_folder("Archive", "X"), Err(Error::NotFound));
    assert_eq!(s.rename_folder("Attic", "work 2026"), Err(Error::Exists));
    assert_eq!(s.rename_folder("", "X"), Err(Error::InvalidName));
    assert!(matches!(s.load(&note), Err(Error::NotFound)));
    assert_eq!(s.load(&p("Attic/Old.md")).unwrap().text, "Old");
}

#[test]
fn move_note_between_folders() {
    let (fs, s) = store();
    s.create_folder("Work").unwrap();
    let note = s.create("", "Task").unwrap();
    s.create("Work", "Task").unwrap();
    let moved = s.move_note(&note, "Work").unwrap();
    assert_eq!(moved, p("Work/Task 2.md"));
    assert_eq!(s.move_note(&moved, "Work").unwrap(), moved);
    assert_eq!(s.move_note(&moved, "").unwrap(), p("Task 2.md"));
    assert_eq!(s.move_note(&p("Task 2.md"), "Nowhere"), Err(Error::NotFound));
    assert_eq!(s.move_note(&p("Task 2.md"), ".trash"), Err(Error::InvalidName));
    assert_eq!(tree(&fs), vec![".trash", "Sticky", "Task 2.md", "Work", "Work/Task.md"]);
}

#[test]
fn delete_folder_moves_its_notes_to_the_trash() {
    let (fs, s) = store();
    s.create_folder("Work").unwrap();
    s.create("Work", "One").unwrap();
    s.create("Work", "Two").unwrap();
    fs.write(&p("Work/.Two.md.tmp"), b"half").unwrap();
    s.delete_folder("Work").unwrap();
    assert_eq!(s.folders().unwrap(), vec!["Sticky"]);
    let bin = s.list_trash().unwrap();
    assert_eq!(titles(&bin), vec!["One", "Two"]);
    assert!(bin.iter().all(|e| e.folder == "Work"));
    assert_eq!(s.delete_folder("Work"), Err(Error::NotFound));
    assert_eq!(s.delete_folder(""), Err(Error::InvalidName));
    assert_eq!(s.delete_folder(TRASH), Err(Error::InvalidName));
}

#[test]
fn delete_folder_leaves_files_that_are_not_notes() {
    let (fs, s) = store();
    s.create_folder("Work").unwrap();
    s.create("Work", "One").unwrap();
    fs.write(&p("Work/photo.png"), b"png").unwrap();
    assert_eq!(s.delete_folder("Work"), Err(Error::NotEmpty));
    assert_eq!(tree(&fs), vec![".trash", ".trash/.One.md.from", ".trash/One.md", "Sticky", "Work", "Work/photo.png"]);
}

// ---- listing ----

#[test]
fn listing_is_sorted_by_title_without_regard_to_case() {
    let (_, s) = store();
    s.create_folder("Work").unwrap();
    for (folder, text) in [("", "banana"), ("Work", "# Apple\nred\nround"), ("", "cherry"), ("", "# apple pie")] {
        s.create(folder, text).unwrap();
    }
    s.save(&p("Sticky/sticky-01.md"), "Beta").unwrap();
    let all = s.list(None).unwrap();
    assert_eq!(titles(&all), vec!["Apple", "apple pie", "banana", "Beta", "cherry"]);
    assert_eq!(all[0], Entry {
        path: p("Work/Apple.md"),
        folder: String::from("Work"),
        name: String::from("Apple.md"),
        title: String::from("Apple"),
        preview: String::from("red"),
        size: 17,
        read_only: false,
    });
    assert_eq!(titles(&s.list(Some("")).unwrap()), vec!["apple pie", "banana", "cherry"]);
    assert_eq!(titles(&s.list(Some("Work")).unwrap()), vec!["Apple"]);
    assert_eq!(s.list(Some("Nowhere")), Err(Error::NotFound));
    assert_eq!(s.list(Some(TRASH)), Err(Error::InvalidName));
}

#[test]
fn listing_hides_hidden_and_temporary_files() {
    let (fs, s) = store();
    s.create("", "Shown").unwrap();
    for rel in [".secret.md", "draft.tmp", ".Shown.md.tmp", "readme.txt", ".md"] {
        fs.write(&p(rel), b"hidden").unwrap();
    }
    fs.create_dir(&p("Folder.md")).unwrap();
    fs.create_dir(&p(".cache")).unwrap();
    fs.write(&p(".cache/x.md"), b"hidden").unwrap();
    s.trash(&s.create("", "Deleted").unwrap()).unwrap();
    assert_eq!(titles(&s.list(None).unwrap()), vec!["Shown"]);
    assert_eq!(s.folders().unwrap(), vec!["Folder.md", "Sticky"]);
    assert!(s.search(None, "hidden").unwrap().is_empty());
}

#[test]
fn listing_falls_back_to_the_file_name_and_bounds_the_title() {
    let (fs, s) = store();
    fs.write(&p("Empty.md"), b"").unwrap();
    fs.write(&p("Long.md"), "z".repeat(5000).as_bytes()).unwrap();
    fs.write(&p("Broken.md"), b"ok \xff\xfe rest").unwrap();
    let list = s.list(None).unwrap();
    assert_eq!(titles(&list), vec!["Empty", "ok", "z".repeat(TITLE_MAX).as_str()]);
    assert_eq!(list[2].size, 5000);
}

// ---- search ----

#[test]
fn search_finds_title_and_body_without_regard_to_case() {
    let (_, s) = store();
    s.create_folder("Work").unwrap();
    s.create("", "# Groceries\nMilk, EGGS and bread").unwrap();
    s.create("Work", "# Meeting\nbring eggs for the team").unwrap();
    s.create("Work", "# Budget\nnumbers").unwrap();
    let hits = s.search(None, "eggs").unwrap();
    assert_eq!(hits.iter().map(|h| (h.entry.title.as_str(), h.offset)).collect::<Vec<_>>(), vec![
        ("Groceries", 18),
        ("Meeting", 16)
    ]);
    assert_eq!(s.search(None, "MEETING").unwrap()[0].offset, 2);
    assert_eq!(s.search(Some("Work"), "eggs").unwrap().len(), 1);
    assert_eq!(s.search(Some(""), "budget").unwrap().len(), 0);
    assert!(s.search(None, "").unwrap().is_empty());
    assert!(s.search(None, "eggsx").unwrap().is_empty());
}

#[test]
fn search_offsets_are_bytes_in_non_ascii_text() {
    let (_, s) = store();
    // Vietnamese test data: the match follows multi-byte characters and differs in case.
    let text = "# Việc cần làm\nĐi chợ mua PHỞ và cà phê";
    let path = s.create("", text).unwrap();
    let hits = s.search(None, "phở").unwrap();
    assert_eq!(hits.len(), 1);
    assert_eq!(hits[0].entry.path, path);
    assert_eq!(hits[0].offset, text.find("PHỞ").unwrap());
    assert_eq!(s.search(None, "đi CHỢ").unwrap()[0].offset, text.find("Đi").unwrap());
    assert_eq!(s.search(None, "VIỆC").unwrap()[0].offset, 2);
    // A character whose lower case is longer than itself does not shift the offset.
    let path = s.create("", "İİ end").unwrap();
    let hit = &s.search(None, "END").unwrap()[0];
    assert_eq!((hit.entry.path.as_str(), hit.offset), (path.as_str(), 5));
}

// ---- large notes, limits, fingerprints ----

#[test]
fn a_note_over_the_edit_limit_is_read_only() {
    let (fs, s) = store();
    fs.write(&p("Big.md"), format!("# Big\n{}", "x".repeat(EDIT_MAX)).as_bytes()).unwrap();
    fs.write(&p("Edge.md"), "y".repeat(EDIT_MAX).as_bytes()).unwrap();
    let list = s.list(Some("")).unwrap();
    assert_eq!(list.iter().map(|e| (e.title.as_str(), e.read_only)).collect::<Vec<_>>(), vec![
        ("Big", true),
        ("y".repeat(TITLE_MAX).as_str(), false)
    ]);
    let big = s.load(&p("Big.md")).unwrap();
    assert!(big.read_only);
    assert_eq!(big.text.len(), EDIT_MAX);
    assert_eq!(big.fingerprint.size as usize, EDIT_MAX + 6);
    assert!(!s.load(&p("Edge.md")).unwrap().read_only);
    assert_eq!(s.save(&p("Big.md"), "# Big\nshort"), Err(Error::TooLarge));
    assert_eq!(s.save(&p("Edge.md"), &"y".repeat(EDIT_MAX + 1)), Err(Error::TooLarge));
    assert_eq!(s.create("", &"y".repeat(EDIT_MAX + 1)), Err(Error::TooLarge));
    assert_eq!(content(&fs, "Big.md").unwrap().len(), EDIT_MAX + 6);
    // It can still be moved to the trash.
    s.trash(&p("Big.md")).unwrap();
}

#[test]
fn a_note_that_is_not_utf8_is_read_only() {
    let (fs, s) = store();
    fs.write(&p("Broken.md"), b"ok \xff\xfe rest").unwrap();
    let note = s.load(&p("Broken.md")).unwrap();
    assert_eq!((note.text.as_str(), note.read_only), ("ok ", true));
}

/// Three folders of 250 bytes and one of `last` below `top`, made one by one: close to the path limit.
fn deep_dir(fs: &Rc<MemFs>, top: &str, last: usize) -> String {
    let mut dir = String::from(top);
    for n in [250, 250, 250, last] {
        dir = format!("{dir}/{}", "d".repeat(n));
        fs.create_dir(&dir).unwrap();
    }
    dir
}

#[test]
fn paths_over_the_limit_are_errors_not_truncated() {
    // The root alone leaves too little room for a note with a 40-byte name.
    let fs = disk();
    let deep = deep_dir(&fs, "/home/u", 203);
    let root = format!("{deep}/NotesArchive");
    let s = Store::open(fs.clone(), &root).unwrap();
    assert_eq!(s.create("", "short").unwrap(), format!("{root}/short.md"));
    assert_eq!(s.create("", &"t".repeat(40)), Err(Error::PathTooLong));
    s.create_folder("Folder").unwrap();
    let note = s.create("", &"t".repeat(31)).unwrap();
    assert_eq!(s.move_note(&note, "Folder"), Err(Error::PathTooLong));
    assert_eq!(s.save(&note, &"t".repeat(40)).unwrap(), note); // content saved, name kept
    assert_eq!(s.load(&note).unwrap().text, "t".repeat(40));
    // Renaming a folder must not push its notes over the limit.
    let inside = s.create("Folder", &"n".repeat(20)).unwrap();
    assert_eq!(s.rename_folder("Folder", &"F".repeat(30)), Err(Error::PathTooLong));
    assert!(s.load(&inside).is_ok());
    // Nothing was created under a shortened name.
    assert_eq!(fs.children(&root).len(), 6);

    // A root that cannot hold the layout at all.
    let fs = disk();
    fs.create_dir("/home/u/a").unwrap();
    let long_root = deep_dir(&fs, "/home/u/a", 206);
    assert_eq!(long_root.len(), 969);
    fs.create_dir(&format!("{long_root}/{}", "s".repeat(50))).unwrap();
    assert!(matches!(Store::open(fs, &format!("{long_root}/{}/Notes", "s".repeat(50))), Err(Error::PathTooLong)));
}

#[test]
fn names_too_long_for_a_safe_save_are_refused() {
    let (fs, s) = store();
    // A file put there by something else: 251 bytes of name, so `.<name>.tmp` would pass NAME_MAX.
    let name = format!("{}.md", "n".repeat(248));
    fs.write(&p(&name), b"Foreign").unwrap();
    assert_eq!(s.list(None).unwrap().len(), 1);
    assert_eq!(s.load(&p(&name)).unwrap().text, "Foreign");
    assert_eq!(s.save(&p(&name), "Foreign\nedit"), Err(Error::PathTooLong));
    assert_eq!(content(&fs, &name).unwrap(), "Foreign");
    // Trashing cuts the name to the usual stem length, so it always fits; restoring keeps that name,
    // because the old one leaves no room for a save.
    let trashed = s.trash(&p(&name)).unwrap();
    assert_eq!(trashed, p(&format!(".trash/{}.md", "n".repeat(STEM_MAX))));
    assert_eq!(s.restore(&trashed).unwrap(), p(&format!("{}.md", "n".repeat(STEM_MAX))));
}

#[test]
fn fingerprint_changes_when_the_file_changes() {
    let (fs, s) = store();
    let path = s.create("", "# Note\nfirst").unwrap();
    let loaded = s.load(&path).unwrap();
    assert_eq!(loaded.fingerprint, s.fingerprint(&path).unwrap());
    assert_eq!(loaded.fingerprint, Fingerprint::of(b"# Note\nfirst"));
    // Another app edits the file: same size, different content.
    fs.write(&path, b"# Note\nfirsT").unwrap();
    let changed = s.fingerprint(&path).unwrap();
    assert_eq!(changed.size, loaded.fingerprint.size);
    assert_ne!(changed, loaded.fingerprint);
    // After its own save an app knows the new value without reading back.
    s.save(&path, "# Note\nsecond version").unwrap();
    assert_eq!(s.fingerprint(&path).unwrap(), Fingerprint::of(b"# Note\nsecond version"));
    assert_eq!(s.fingerprint(&p("Gone.md")), Err(Error::NotFound));
}

#[test]
fn errno_values_map_to_errors() {
    assert_eq!(Error::from_errno(-2), Error::NotFound);
    assert_eq!(Error::from_errno(-17), Error::Exists);
    assert_eq!(Error::from_errno(-36), Error::PathTooLong);
    assert_eq!(Error::from_errno(-39), Error::NotEmpty);
    assert_eq!(Error::from_errno(-28), Error::Io(-28));
}

#[test]
fn stickies_take_the_lowest_free_number() {
    let (_, s) = store();
    let a = s.create_sticky("one").unwrap();
    let b = s.create_sticky("two").unwrap();
    assert!(a.ends_with("/Sticky/sticky-01.md") && b.ends_with("/Sticky/sticky-02.md"));
    s.trash(&a).unwrap();
    assert_eq!(s.create_sticky("three").unwrap(), a);
    assert!(is_sticky_name("sticky-07.md") && !is_sticky_name("sticky-7.md") && !is_sticky_name("sticky-../x.md"));
    assert!(!is_sticky_name("note.md") && !is_sticky_name("sticky-ab.md"));
}

#[test]
fn a_note_can_become_a_sticky_and_come_back() {
    let (_, s) = store();
    let note = s.create("", "Shopping\nmilk").unwrap();
    let sticky = s.stick(&note).unwrap();
    assert!(sticky.ends_with("/Sticky/sticky-01.md"));
    assert!(s.load(&note).is_err());
    assert_eq!(s.load(&sticky).unwrap().text, "Shopping\nmilk");
    assert_eq!(s.stick(&sticky), Err(Error::Reserved));
    assert_eq!(s.unstick(&sticky).unwrap(), note);
    assert_eq!(s.load(&note).unwrap().text, "Shopping\nmilk");
    assert_eq!(s.unstick(&note), Err(Error::InvalidName));
}
