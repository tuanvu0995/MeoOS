//! Host tests for the trash: a loss of power after every single change of every operation that changes the
//! disk (run by tools/test-trash.sh). After each one the file must be in exactly one place and the listing
//! must be consistent; tests.rs has the helpers.

use super::memfs::*;
use super::tests::*;
use super::*;

#[test]
fn power_loss_while_trashing() {
    for path in ["/home/u/docs/a.txt", "/mnt/usb/docs/a.txt"] {
        let setup = |fs: &MemFs| {
            fs.add_file(path, "DATA");
            fs.add_file(&join(parent(path), "other"), "o");
        };
        at_every_power_loss(
            setup,
            |fs| {
                let _ = trash(fs).trash(path);
            },
            |fs| {
                let t = trash(fs);
                let items = check_consistent(fs);
                // the file is in exactly one place: where it was, or in the trash with its origin known
                match (fs.file(path), items.as_slice()) {
                    (Some(text), []) => assert_eq!(text, "DATA"),
                    (None, [item]) => {
                        assert_eq!(item.original.as_deref(), Some(path));
                        assert_eq!(t.restore(item).as_deref(), Ok(path));
                        assert_eq!(fs.file(path).as_deref(), Some("DATA"));
                    }
                    (at, items) => panic!("file at origin: {at:?}, in the trash: {items:?}"),
                }
                // and trashing works afterwards
                assert_eq!(t.trash(path), Ok(()));
                assert_eq!(check_consistent(fs).len(), 1);
                assert_eq!(fs.file(&join(parent(path), "other")).as_deref(), Some("o"));
            },
        );
    }
}

#[test]
fn power_loss_while_trashing_a_directory() {
    let setup = |fs: &MemFs| fs.add_file("/home/u/proj/src/main.rs", "DATA");
    at_every_power_loss(
        setup,
        |fs| {
            let _ = trash(fs).trash("/home/u/proj");
        },
        |fs| {
            let items = check_consistent(fs);
            let at_origin = fs.file("/home/u/proj/src/main.rs");
            let in_trash = fs.file("/home/u/.trash/files/proj/src/main.rs");
            assert!(at_origin.is_some() != in_trash.is_some(), "{at_origin:?} {in_trash:?}");
            assert_eq!(items.len(), in_trash.is_some() as usize);
            assert_eq!(at_origin.or(in_trash).as_deref(), Some("DATA"));
        },
    );
}

#[test]
fn power_loss_while_restoring() {
    // with missing parents, and with the place taken
    for taken in [false, true] {
        let setup = |fs: &MemFs| {
            fs.add_file("/home/u/a/b/doc.txt", "DATA");
            assert_eq!(trash(fs).trash("/home/u/a/b/doc.txt"), Ok(()));
            fs.nodes.borrow_mut().remove("/home/u/a/b");
            fs.nodes.borrow_mut().remove("/home/u/a");
            if taken {
                fs.add_file("/home/u/a/b/doc.txt", "newer");
            }
        };
        let back = if taken {
            "/home/u/a/b/doc 2.txt"
        } else {
            "/home/u/a/b/doc.txt"
        };
        at_every_power_loss(
            setup,
            |fs| {
                let _ = trash(fs).restore(&trash(fs).list()[0]);
            },
            |fs| {
                let items = check_consistent(fs);
                match (fs.file(back), items.as_slice()) {
                    (Some(text), []) => assert_eq!(text, "DATA"),
                    (None, [item]) => {
                        assert_eq!(trash(fs).restore(item).as_deref(), Ok(back));
                        assert_eq!(fs.file(back).as_deref(), Some("DATA"));
                    }
                    (at, items) => panic!("restored: {at:?}, in the trash: {items:?}"),
                }
                assert!(check_consistent(fs).is_empty());
                assert!(fs.below("/home/u/.trash/info").is_empty());
                if taken {
                    assert_eq!(fs.file("/home/u/a/b/doc.txt").as_deref(), Some("newer"));
                }
            },
        );
    }
}

#[test]
fn power_loss_while_deleting() {
    let setup = |fs: &MemFs| {
        for f in ["a/1", "a/b/2", "a/b/c/3", "4"] {
            fs.add_file(&format!("/home/u/proj/{f}"), "x");
        }
        fs.add_file("/home/u/keep.txt", "KEEP");
        assert_eq!(trash(fs).trash("/home/u/proj"), Ok(()));
        assert_eq!(trash(fs).trash("/home/u/keep.txt"), Ok(()));
    };
    let delete = |fs: &MemFs| {
        let t = trash(fs);
        let _ = t.delete(find(&t.list(), "proj"));
    };
    at_every_power_loss(setup, delete, |fs| {
        let t = trash(fs);
        // half deleted is still listed, so it can be finished; the other item is untouched
        let items = check_consistent(fs);
        if let Some(item) = items.iter().find(|i| i.stored == "proj") {
            assert_eq!(t.delete(item), Ok(()));
        }
        let left = check_consistent(fs);
        assert!(left.len() == 1 && left[0].stored == "keep.txt");
        assert_eq!(fs.below("/home/u/.trash/files"), ["/home/u/.trash/files/keep.txt"]);
        assert_eq!(
            fs.below("/home/u/.trash/info"),
            ["/home/u/.trash/info/keep.txt.trashinfo"]
        );
        assert_eq!(t.restore(&left[0]).as_deref(), Ok("/home/u/keep.txt"));
        assert_eq!(fs.file("/home/u/keep.txt").as_deref(), Some("KEEP"));
    });
}

#[test]
fn power_loss_while_emptying_or_purging() {
    let setup = |fs: &MemFs| {
        fs.clock.set(build_date());
        for path in ["/home/u/d/f", "/home/u/g", "/mnt/usb/h"] {
            fs.add_file(path, "x");
        }
        for path in ["/home/u/d", "/home/u/g", "/mnt/usb/h"] {
            assert_eq!(trash(fs).trash(path), Ok(()));
        }
    };
    let now = build_date() + 40 * DAY;
    let ops: [&dyn Fn(&MemFs) -> Result<usize>; 2] =
        [&|fs| trash(fs).empty(), &|fs| trash(fs).purge(now, 30, build_date())];
    for op in ops {
        at_every_power_loss(
            setup,
            |fs| {
                let _ = op(fs);
            },
            |fs| {
                let left = check_consistent(fs).len();
                assert_eq!(op(fs), Ok(left));
                assert!(check_consistent(fs).is_empty());
                for dir in [HOME_TRASH, USB_TRASH] {
                    assert!(fs.below(&join(dir, FILES_DIR)).is_empty() && fs.below(&join(dir, INFO_DIR)).is_empty());
                }
            },
        );
    }
}
