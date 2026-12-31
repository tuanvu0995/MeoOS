//! Host tests for the trash (run by tools/test-trash.sh), over the file system in memfs.rs: the info file,
//! every operation, the refusals, and a loss of power at every step of every operation that changes the disk.

use super::memfs::*;
use super::storage::errno;
use super::*;

/// Bytes a stored name may have: a file name less `.trashinfo`.
const STORED_MAX: usize = NAME_MAX - INFO_SUFFIX.len();

pub fn trash(fs: &MemFs) -> Trash<&MemFs> {
    Trash::new(fs, HOME, UID)
}

pub const HOME_TRASH: &str = "/home/u/.trash";
pub const USB_TRASH: &str = "/mnt/usb/.Trash-1000";

pub fn find<'a>(items: &'a [Item], stored: &str) -> &'a Item {
    items
        .iter()
        .find(|i| i.stored == stored)
        .unwrap_or_else(|| panic!("{stored} is not in the trash"))
}

/// What must hold whenever nobody is in the middle of a call: the listing shows exactly the stored items,
/// and after a listing every info file has its item.
pub fn check_consistent(fs: &MemFs) -> Vec<Item> {
    let items = trash(fs).list();
    for dir in [HOME_TRASH, USB_TRASH] {
        let stored: Vec<String> = fs
            .below(&join(dir, FILES_DIR))
            .into_iter()
            .filter(|p| parent(parent(p)) == dir)
            .collect();
        for p in &stored {
            assert!(items.iter().any(|i| i.stored == file_name(p)), "{p} is not listed");
        }
        for p in fs.below(&join(dir, INFO_DIR)) {
            let name = file_name(&p).strip_suffix(INFO_SUFFIX).unwrap();
            assert!(stored.iter().any(|s| file_name(s) == name), "{p} has no item");
        }
    }
    for i in &items {
        let dir = if i.volume == "/" { HOME_TRASH } else { USB_TRASH };
        assert!(
            fs.get(&join(&join(dir, FILES_DIR), &i.stored)).is_some(),
            "{} is listed but not there",
            i.stored
        );
    }
    items
}

/// Run `op` again and again on a fresh file system, losing power one change later each time, until it
/// runs to its end. `check` sees the disk after each power loss (with the power back on).
pub fn at_every_power_loss(setup: impl Fn(&MemFs), op: impl Fn(&MemFs), check: impl Fn(&MemFs)) {
    for n in 1.. {
        let fs = MemFs::new();
        setup(&fs);
        fs.changes.set(0);
        fs.power_off_at.set(n);
        op(&fs);
        let lost_power = fs.changes.get() >= n;
        fs.power_off_at.set(usize::MAX);
        check(&fs);
        if !lost_power {
            assert!(n > 1, "the operation changed nothing");
            return;
        }
        assert!(n < 1000);
    }
}

// ---------------------------------------------------------------- trash, list, restore

#[test]
fn trash_and_restore_a_file() {
    let fs = MemFs::new();
    let t = trash(&fs);
    fs.add_file("/home/u/docs/a.txt", "hello");
    assert_eq!(t.trash("/home/u/docs/a.txt"), Ok(()));
    assert_eq!(fs.get("/home/u/docs/a.txt"), None);
    assert_eq!(fs.file("/home/u/.trash/files/a.txt").as_deref(), Some("hello"));
    let items = check_consistent(&fs);
    assert_eq!(
        items,
        [Item {
            volume: String::from("/"),
            stored: String::from("a.txt"),
            original: Some(String::from("/home/u/docs/a.txt")),
            deleted: Some(fs.clock.get()),
            is_dir: false,
            size: 5
        }]
    );
    assert_eq!(items[0].name(), "a.txt");
    assert_eq!(t.restore(&items[0]).as_deref(), Ok("/home/u/docs/a.txt"));
    assert_eq!(fs.file("/home/u/docs/a.txt").as_deref(), Some("hello"));
    assert!(check_consistent(&fs).is_empty());
    assert!(fs.below("/home/u/.trash/info").is_empty());
    assert_eq!(t.restore(&items[0]), Err(TrashError::NotFound));
}

// A list read earlier may name a stored name that has been freed and used again since.
#[test]
fn an_old_list_cannot_reach_a_newer_item_of_the_same_name() {
    let fs = MemFs::new();
    let t = trash(&fs);
    fs.add_file("/home/u/a.txt", "old");
    assert_eq!(t.trash("/home/u/a.txt"), Ok(()));
    let old = check_consistent(&fs)[0].clone();
    assert_eq!(t.delete(&old), Ok(()));
    assert_eq!(t.delete(&old), Ok(())); // already done

    // the same stored name, a later time
    fs.clock.set(fs.clock.get() + 5);
    fs.add_file("/home/u/a.txt", "new");
    assert_eq!(t.trash("/home/u/a.txt"), Ok(()));
    assert_eq!(t.delete(&old), Err(TrashError::NotFound));
    assert_eq!(t.restore(&old), Err(TrashError::NotFound));
    assert_eq!(fs.file("/home/u/.trash/files/a.txt").as_deref(), Some("new"));
    let new = check_consistent(&fs)[0].clone();
    assert_eq!(t.delete(&new), Ok(()));

    // the same time, a folder in the place of the file
    fs.add_file("/home/u/a.txt/inside", "x");
    assert_eq!(t.trash("/home/u/a.txt"), Ok(()));
    assert_eq!(t.delete(&new), Err(TrashError::NotFound));
    assert_eq!(t.restore(&new), Err(TrashError::NotFound));
    assert_eq!(check_consistent(&fs).len(), 1);
}

#[test]
fn trash_a_directory_with_its_content() {
    let fs = MemFs::new();
    let t = trash(&fs);
    fs.add_file("/home/u/proj/src/main.rs", "fn main() {}");
    fs.add_file("/home/u/proj/readme", "r");
    assert_eq!(t.trash("/home/u/proj"), Ok(()));
    let items = check_consistent(&fs);
    assert!(items.len() == 1 && items[0].is_dir && items[0].size == 0);
    assert_eq!(
        fs.file("/home/u/.trash/files/proj/src/main.rs").as_deref(),
        Some("fn main() {}")
    );
    assert_eq!(t.restore(&items[0]).as_deref(), Ok("/home/u/proj"));
    assert_eq!(fs.file("/home/u/proj/src/main.rs").as_deref(), Some("fn main() {}"));
}

#[test]
fn same_name_gets_a_numbered_stored_name() {
    let fs = MemFs::new();
    let t = trash(&fs);
    for (dir, text) in [("a", "1"), ("b", "2"), ("c", "3")] {
        fs.add_file(&format!("/home/u/{dir}/note.txt"), text);
        assert_eq!(t.trash(&format!("/home/u/{dir}/note.txt")), Ok(()));
    }
    let items = check_consistent(&fs);
    assert_eq!(find(&items, "note.txt").original.as_deref(), Some("/home/u/a/note.txt"));
    assert_eq!(
        find(&items, "note.txt.2").original.as_deref(),
        Some("/home/u/b/note.txt")
    );
    assert_eq!(
        find(&items, "note.txt.3").original.as_deref(),
        Some("/home/u/c/note.txt")
    );
    assert_eq!(find(&items, "note.txt.3").name(), "note.txt");
    // a restored item gets its own name back, not the stored one
    assert_eq!(
        t.restore(find(&items, "note.txt.2")).as_deref(),
        Ok("/home/u/b/note.txt")
    );
    assert_eq!(fs.file("/home/u/b/note.txt").as_deref(), Some("2"));
    // a name that is free again is used again
    fs.add_file("/home/u/d/note.txt", "4");
    assert_eq!(t.trash("/home/u/d/note.txt"), Ok(()));
    assert_eq!(
        find(&check_consistent(&fs), "note.txt.2").original.as_deref(),
        Some("/home/u/d/note.txt")
    );
}

#[test]
fn a_stored_item_without_info_is_never_replaced() {
    let fs = MemFs::new();
    fs.add_file("/home/u/.trash/files/a.txt", "old, info lost");
    fs.add("/home/u/.trash/info", Node::Dir);
    fs.add_file("/home/u/a.txt", "new");
    assert_eq!(trash(&fs).trash("/home/u/a.txt"), Ok(()));
    assert_eq!(fs.file("/home/u/.trash/files/a.txt").as_deref(), Some("old, info lost"));
    assert_eq!(fs.file("/home/u/.trash/files/a.txt.2").as_deref(), Some("new"));
}

#[test]
fn long_names_are_cut_to_leave_room_for_the_info_suffix() {
    let fs = MemFs::new();
    let t = trash(&fs);
    // test data in Vietnamese: 3-byte characters, so the cut must fall between two of them
    let name = format!("{}.txt", "\u{1ec7}".repeat(83));
    assert!(name.len() == 253 && name.len() <= NAME_MAX);
    let path = join("/home/u", &name);
    for text in ["1", "2"] {
        fs.add_file(&path, text);
        assert_eq!(t.trash(&path), Ok(()));
    }
    let items = check_consistent(&fs);
    let first = "\u{1ec7}".repeat(81);
    let second = format!("{}.2", "\u{1ec7}".repeat(81));
    assert!(first.len() <= STORED_MAX && first.len() + 3 > STORED_MAX);
    assert_eq!(find(&items, &first).original.as_deref(), Some(path.as_str()));
    assert_eq!(find(&items, &second).original.as_deref(), Some(path.as_str()));
    assert!(fs
        .below("/home/u/.trash/info")
        .iter()
        .all(|p| file_name(p).len() <= NAME_MAX));
    // both come back under the full name
    assert_eq!(t.restore(find(&items, &second)).as_deref(), Ok(path.as_str()));
    assert_eq!(fs.file(&path).as_deref(), Some("2"));
}

#[test]
fn restore_creates_missing_parents() {
    let fs = MemFs::new();
    let t = trash(&fs);
    fs.add_file("/home/u/a/b/c/deep.txt", "x");
    assert_eq!(t.trash("/home/u/a/b/c/deep.txt"), Ok(()));
    for dir in ["/home/u/a/b/c", "/home/u/a/b", "/home/u/a"] {
        fs.nodes.borrow_mut().remove(dir);
    }
    assert_eq!(t.restore(&t.list()[0]).as_deref(), Ok("/home/u/a/b/c/deep.txt"));
    assert_eq!(fs.file("/home/u/a/b/c/deep.txt").as_deref(), Some("x"));
    // a file where a folder is needed: nothing moves
    fs.add_file("/home/u/p/q.txt", "y");
    assert_eq!(t.trash("/home/u/p/q.txt"), Ok(()));
    fs.nodes.borrow_mut().remove("/home/u/p");
    fs.add_file("/home/u/p", "now a file");
    assert_eq!(t.restore(&t.list()[0]), Err(TrashError::Io(errno::NOTDIR)));
    assert_eq!(check_consistent(&fs).len(), 1);
}

#[test]
fn restore_never_replaces_what_took_the_place() {
    let fs = MemFs::new();
    let t = trash(&fs);
    let put_back = |path: &str, text: &str| {
        fs.add_file(path, text);
        assert_eq!(t.trash(path), Ok(()));
        fs.add_file(path, "newer");
        let item = t
            .list()
            .into_iter()
            .find(|i| i.original.as_deref() == Some(path))
            .unwrap();
        let to = t.restore(&item).unwrap();
        assert_eq!(fs.file(&to).as_deref(), Some(text));
        assert_eq!(fs.file(path).as_deref(), Some("newer"));
        to
    };
    assert_eq!(put_back("/home/u/report.txt", "1"), "/home/u/report 2.txt");
    assert_eq!(put_back("/home/u/report.txt", "2"), "/home/u/report 3.txt");
    assert_eq!(put_back("/home/u/Makefile", "3"), "/home/u/Makefile 2");
    assert_eq!(put_back("/home/u/.profile", "4"), "/home/u/.profile 2");
    assert_eq!(put_back("/home/u/a.tar.gz", "5"), "/home/u/a.tar 2.gz");
    // a long name is cut so that the number and the extension fit
    let long = format!("/home/u/{}.txt", "n".repeat(NAME_MAX - 4));
    let to = put_back(&long, "6");
    assert_eq!(to, format!("/home/u/{} 2.txt", "n".repeat(NAME_MAX - 6)));
    assert_eq!(file_name(&to).len(), NAME_MAX);
    // a folder keeps its dots
    fs.add_file("/home/u/v1.2/f", "7");
    assert_eq!(t.trash("/home/u/v1.2"), Ok(()));
    fs.add("/home/u/v1.2", Node::Dir);
    assert_eq!(t.restore(&t.list()[0]).as_deref(), Ok("/home/u/v1.2 2"));
    assert_eq!(fs.file("/home/u/v1.2 2/f").as_deref(), Some("7"));
    assert!(check_consistent(&fs).is_empty());
}

#[test]
fn info_without_item_is_removed_by_list() {
    let fs = MemFs::new();
    fs.add_file("/home/u/keep.txt", "k");
    assert_eq!(trash(&fs).trash("/home/u/keep.txt"), Ok(()));
    fs.add_file(
        "/home/u/.trash/info/gone.txt.trashinfo",
        &info_text("/home/u/gone.txt", 5),
    );
    fs.add_file("/home/u/.trash/info/empty.trashinfo", "");
    fs.add_file("/home/u/.trash/info/notes", "not an info file: left alone");
    let items = trash(&fs).list();
    assert!(items.len() == 1 && items[0].stored == "keep.txt");
    assert_eq!(
        fs.below("/home/u/.trash/info"),
        ["/home/u/.trash/info/keep.txt.trashinfo", "/home/u/.trash/info/notes"]
    );
}

#[test]
fn item_without_usable_info_goes_home() {
    let fs = MemFs::new();
    let t = trash(&fs);
    fs.add_file("/home/u/.trash/files/lost.txt", "a");
    fs.add_file("/home/u/.trash/files/damaged.txt", "b");
    fs.add_file("/home/u/.trash/info/damaged.txt.trashinfo", "\0\0garbage");
    fs.add_file("/home/u/.trash/files/dots.txt", "c");
    fs.add_file(
        "/home/u/.trash/info/dots.txt.trashinfo",
        "[Trash Info]\nPath=/home/u/../../etc/passwd\nDeletionDate=2026-12-24T09:04:58\n",
    );
    let items = check_consistent(&fs);
    for name in ["lost.txt", "damaged.txt", "dots.txt"] {
        let item = find(&items, name);
        assert_eq!((item.original.as_deref(), item.name()), (None, name));
        assert_eq!(t.restore(item), Ok(join(HOME, name)));
    }
    assert_eq!(find(&items, "lost.txt").deleted, None);
    assert!(find(&items, "dots.txt").deleted.is_some());
    assert!(check_consistent(&fs).is_empty());
}

#[test]
fn nothing_to_list_before_the_first_use() {
    let fs = MemFs::new();
    assert!(trash(&fs).list().is_empty());
    assert_eq!(trash(&fs).empty(), Ok(0));
    assert!(fs.get(HOME_TRASH).is_none(), "listing must not create the trash");
    // an item of a volume this user has no trash on
    let item = Item {
        volume: String::from("/other"),
        stored: String::from("a"),
        original: None,
        deleted: None,
        is_dir: false,
        size: 0,
    };
    assert_eq!(trash(&fs).restore(&item), Err(TrashError::NotFound));
    for bad in ["", "a/b", "..", "."] {
        let item = Item {
            stored: String::from(bad),
            volume: String::from("/"),
            ..item.clone()
        };
        assert_eq!(trash(&fs).delete(&item), Err(TrashError::InvalidPath));
    }
}

// ---------------------------------------------------------------- volumes

#[test]
fn an_item_stays_on_its_volume() {
    let fs = MemFs::new();
    let t = trash(&fs);
    fs.add_file("/mnt/usb/photos/my cat.jpg", "jpeg");
    assert_eq!(t.trash("/mnt/usb/photos/my cat.jpg"), Ok(()));
    assert_eq!(
        fs.file("/mnt/usb/.Trash-1000/files/my cat.jpg").as_deref(),
        Some("jpeg")
    );
    assert!(fs.get(HOME_TRASH).is_none());
    // the path is recorded relative to the mount point, so the drive can be read elsewhere
    let text = fs.file("/mnt/usb/.Trash-1000/info/my cat.jpg.trashinfo").unwrap();
    assert!(text.contains("\nPath=photos/my%20cat.jpg\n"), "{text}");
    let items = check_consistent(&fs);
    assert_eq!(
        (items[0].volume.as_str(), items[0].original.as_deref()),
        (USB, Some("/mnt/usb/photos/my cat.jpg"))
    );
    assert_eq!(t.restore(&items[0]).as_deref(), Ok("/mnt/usb/photos/my cat.jpg"));
    // both trashes are listed together
    fs.add_file("/home/u/a", "1");
    assert_eq!(t.trash("/home/u/a"), Ok(()));
    assert_eq!(t.trash("/mnt/usb/photos/my cat.jpg"), Ok(()));
    let mut volumes: Vec<String> = check_consistent(&fs).into_iter().map(|i| i.volume).collect();
    volumes.sort();
    assert_eq!(volumes, ["/", USB]);
    assert_eq!(t.empty(), Ok(2));
    assert!(check_consistent(&fs).is_empty());
}

#[test]
fn restore_never_copies_across_volumes() {
    let fs = MemFs::new();
    let t = trash(&fs);
    // an info file on the drive that names a place on another volume (the specification allows absolute paths)
    fs.add_file("/mnt/usb/.Trash-1000/files/a.txt", "x");
    fs.add_file(
        "/mnt/usb/.Trash-1000/info/a.txt.trashinfo",
        &info_text("/home/u/a.txt", build_date()),
    );
    let items = check_consistent(&fs);
    assert_eq!(items[0].original.as_deref(), Some("/home/u/a.txt"));
    assert_eq!(t.restore(&items[0]), Err(TrashError::CrossVolume));
    assert_eq!(fs.file("/mnt/usb/.Trash-1000/files/a.txt").as_deref(), Some("x"));
    assert_eq!(check_consistent(&fs).len(), 1);
}

#[test]
fn read_only_and_full_volumes_are_told_apart() {
    let fs = MemFs::new();
    let t = trash(&fs);
    fs.add_file("/mnt/usb/a.txt", "x");
    let usb = fs.volume(USB);
    usb.read_only.set(true);
    let e = t.trash("/mnt/usb/a.txt").unwrap_err();
    assert!(e == TrashError::NoTrashOnVolume && e.can_delete_instead());
    usb.read_only.set(false);
    usb.full.set(true);
    let e = t.trash("/mnt/usb/a.txt").unwrap_err();
    assert!(e == TrashError::NoSpace && e.can_delete_instead());
    // nothing was changed either time
    assert_eq!(fs.below(USB), ["/mnt/usb/a.txt"]);
    // full after the folders exist: the info file cannot be written
    usb.full.set(false);
    fs.add_file("/mnt/usb/b.txt", "y");
    assert_eq!(t.trash("/mnt/usb/b.txt"), Ok(()));
    usb.full.set(true);
    assert_eq!(t.trash("/mnt/usb/a.txt"), Err(TrashError::NoSpace));
    assert_eq!(fs.file("/mnt/usb/a.txt").as_deref(), Some("x"));
    assert_eq!(check_consistent(&fs).len(), 1);
    // a full volume can still be emptied
    assert_eq!(t.empty(), Ok(1));
    // the other errors are about the item, not the volume
    assert!(!TrashError::Denied.can_delete_instead() && !TrashError::NotFound.can_delete_instead());
}

#[test]
fn a_failed_move_gives_the_name_back() {
    let fs = MemFs::new();
    fs.add_file("/home/u/a.txt", "x");
    fs.fail_rename.set(true);
    assert_eq!(trash(&fs).trash("/home/u/a.txt"), Err(TrashError::Io(errno::IO)));
    assert_eq!(fs.file("/home/u/a.txt").as_deref(), Some("x"));
    assert!(fs.below("/home/u/.trash/info").is_empty() && fs.below("/home/u/.trash/files").is_empty());
}

// ---------------------------------------------------------------- refusals and links

#[test]
fn what_is_never_trashed() {
    let fs = MemFs::new();
    let t = trash(&fs);
    fs.add_file("/home/u/a.txt", "x");
    fs.add_file("/mnt/usb/b.txt", "y");
    assert_eq!(t.trash("/home/u/a.txt"), Ok(()));
    assert_eq!(t.trash("/mnt/usb/b.txt"), Ok(()));
    fs.add("/mnt/usb/.Trash-7/files/other", Node::Dir);
    // trash folders of other users, on other volumes, and folders that only have such a name
    fs.add_file("/home/bob/.trash/files/x", "bob's");
    fs.add_file("/home/u/work/.trash/a", "mine, but the name is taken by the rule");
    fs.add_file("/home/u/usb-copy/.Trash-1000/files/x", "z");
    fs.add_file("/mnt/usb/deep/.Trash-7/info/x.trashinfo", "z");
    let before = fs.nodes.borrow().clone();
    for path in [
        "/home/u",
        "/home",
        "/mnt/usb",
        "/home/u/.trash",
        "/home/u/.trash/files",
        "/home/u/.trash/files/a.txt",
        "/home/u/.trash/info/a.txt.trashinfo",
        "/mnt/usb/.Trash-1000",
        "/mnt/usb/.Trash-1000/files/b.txt",
        "/mnt/usb/.Trash-7/files/other",
        "/home/bob/.trash/files/x",
        "/home/bob/.trash",
        "/home/u/work/.trash/a",
        "/home/u/work/.trash",
        "/home/u/usb-copy/.Trash-1000/files/x",
        "/mnt/usb/deep/.Trash-7/info/x.trashinfo",
    ] {
        assert_eq!(t.trash(path), Err(TrashError::Denied), "{path}");
    }
    for path in ["/", "", "relative", "/home/u/", "/home/u/../u/a", "/home//u"] {
        assert_eq!(t.trash(path), Err(TrashError::InvalidPath), "{path}");
    }
    assert_eq!(t.trash("/home/u/nothing"), Err(TrashError::NotFound));
    assert_eq!(*fs.nodes.borrow(), before);
    // names that only look similar are ordinary files
    for path in ["/home/u/work/.trash.bak", "/home/u/work/x.trash", "/home/u/work/.Trashcan"] {
        fs.add_file(path, "x");
        assert_eq!(t.trash(path), Ok(()), "{path}");
    }
}

#[test]
fn links_are_removed_never_followed() {
    let fs = MemFs::new();
    let t = trash(&fs);
    // a link is trashed itself; one inside a trashed folder is deleted as a name, not entered
    fs.add("/home/u/shortcut", Node::Link);
    fs.add("/home/u/proj/link-to-home", Node::Link);
    fs.add_file("/home/u/proj/sub/f", "x");
    assert_eq!(t.trash("/home/u/shortcut"), Ok(()));
    assert_eq!(t.trash("/home/u/proj"), Ok(()));
    let items = check_consistent(&fs);
    assert!(!find(&items, "shortcut").is_dir);
    assert_eq!(t.empty(), Ok(2));
    assert!(fs
        .below(HOME_TRASH)
        .iter()
        .all(|p| p.ends_with("/files") || p.ends_with("/info")));
    // a link in the place of a trash folder is not used: neither read nor written through
    fs.add("/mnt/usb/.Trash-1000", Node::Link);
    fs.add_file("/mnt/usb/a.txt", "y");
    assert!(t.list().is_empty());
    assert_eq!(t.trash("/mnt/usb/a.txt"), Err(TrashError::NoTrashOnVolume));
    assert_eq!(fs.file("/mnt/usb/a.txt").as_deref(), Some("y"));
}
