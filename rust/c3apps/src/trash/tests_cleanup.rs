//! Host tests for the trash: delete, empty, purge and the total size (run by tools/test-trash.sh).
//! tests.rs has the helpers.

use super::memfs::*;
use super::tests::*;
use super::*;

#[test]
fn delete_removes_the_item_and_its_info_only() {
    let fs = MemFs::new();
    let t = trash(&fs);
    fs.add_file("/home/u/proj/a/b/c/deep", "1");
    fs.add_file("/home/u/proj/a/x", "2");
    fs.add("/home/u/proj/empty", Node::Dir);
    fs.add_file("/home/u/keep.txt", "k");
    assert_eq!(t.trash("/home/u/proj"), Ok(()));
    assert_eq!(t.trash("/home/u/keep.txt"), Ok(()));
    let items = check_consistent(&fs);
    assert_eq!(t.delete(find(&items, "proj")), Ok(()));
    assert_eq!(t.delete(find(&items, "proj")), Ok(())); // again: nothing left to do
    let left = check_consistent(&fs);
    assert!(left.len() == 1 && left[0].stored == "keep.txt");
    assert_eq!(
        fs.below("/home/u/.trash/info"),
        ["/home/u/.trash/info/keep.txt.trashinfo"]
    );
    assert_eq!(fs.below("/home/u/.trash/files"), ["/home/u/.trash/files/keep.txt"]);
}

#[test]
fn empty_goes_on_after_a_failure() {
    let fs = MemFs::new();
    let t = trash(&fs);
    fs.add_file("/home/u/a", "1");
    fs.add_file("/mnt/usb/b", "2");
    assert_eq!(t.trash("/home/u/a"), Ok(()));
    assert_eq!(t.trash("/mnt/usb/b"), Ok(()));
    fs.volume("/").read_only.set(true);
    assert_eq!(t.empty(), Err(TrashError::NoTrashOnVolume));
    let left = check_consistent(&fs);
    assert!(
        left.len() == 1 && left[0].stored == "a",
        "the drive's trash was emptied all the same"
    );
}

#[test]
fn purge_deletes_only_what_is_known_to_be_old() {
    let fs = MemFs::new();
    let t = trash(&fs);
    let min = build_date();
    let now = min + 100 * DAY;
    let put = |name: &str, clock: u32| {
        fs.add_file(&join(HOME, name), "x");
        fs.clock.set(clock);
        assert_eq!(t.trash(&join(HOME, name)), Ok(()));
    };
    put("old", now - 31 * DAY);
    put("edge", now - 30 * DAY); // exactly the limit: kept
    put("young", now - DAY);
    put("clock-unset", 0); // written while the clock was not set
    put("before-build", min - 1);
    put("future", now + 1);
    fs.add_file("/home/u/.trash/files/no-info", "x");
    fs.add_file("/home/u/.trash/files/bad-date", "x");
    fs.add_file(
        "/home/u/.trash/info/bad-date.trashinfo",
        "[Trash Info]\nPath=/home/u/bad-date\nDeletionDate=soon\n",
    );

    let items = t.list();
    assert_eq!(find(&items, "old").age_secs(now, min), Some(31 * DAY));
    assert_eq!(find(&items, "young").age_secs(now, min), Some(DAY));
    for unknown in ["clock-unset", "before-build", "future", "no-info", "bad-date"] {
        assert_eq!(find(&items, unknown).age_secs(now, min), None, "{unknown}");
    }
    // the clock is not set (0), or set to something before the build: nothing is touched
    for unset in [0, min - 1] {
        assert_eq!(t.purge(unset, 0, min), Ok(0));
    }
    assert_eq!(t.list().len(), 8);

    assert_eq!(t.purge(now, 30, min), Ok(1));
    let mut left: Vec<String> = check_consistent(&fs).into_iter().map(|i| i.stored).collect();
    left.sort();
    assert_eq!(
        left,
        [
            "bad-date",
            "before-build",
            "clock-unset",
            "edge",
            "future",
            "no-info",
            "young"
        ]
    );
    // a limit of 0 days still spares everything of unknown age
    assert_eq!(t.purge(now, 0, min), Ok(2));
    assert_eq!(check_consistent(&fs).len(), 5);
    // days times seconds does not overflow
    assert_eq!(t.purge(now, u32::MAX, min), Ok(0));
}

#[test]
fn total_size_adds_up_every_file() {
    let fs = MemFs::new();
    let t = trash(&fs);
    assert_eq!(t.total_size(), 0); // no trash folder yet
    assert!(fs.get(HOME_TRASH).is_none(), "measuring must not create the trash");
    fs.add_file("/home/u/a.txt", "12345");
    fs.add_file("/home/u/proj/one", "123");
    fs.add_file("/home/u/proj/sub/deep/two", "1234567");
    fs.add("/home/u/proj/sub/empty", Node::Dir);
    fs.add("/home/u/proj/link-to-home", Node::Link); // not entered: read_dir on a link fails the test
    fs.add_file("/mnt/usb/b", "12");
    for path in ["/home/u/a.txt", "/home/u/proj", "/mnt/usb/b"] {
        assert_eq!(t.trash(path), Ok(()));
    }
    // the info files are not part of the figure, and a folder counts for what is in it
    assert_eq!(t.total_size(), 5 + 3 + 7 + 2);
    assert_eq!(find(&t.list(), "proj").size, 0);
    // a folder that cannot be read is left out, the rest still counts
    fs.unreadable
        .borrow_mut()
        .push(String::from("/home/u/.trash/files/proj/sub"));
    assert_eq!(t.total_size(), 5 + 3 + 2);
    fs.unreadable.borrow_mut().push(String::from("/home/u/.trash/files"));
    assert_eq!(t.total_size(), 2);
    fs.unreadable.borrow_mut().clear();
    assert_eq!(t.empty(), Ok(3));
    assert_eq!(t.total_size(), 0);
}

// ---------------------------------------------------------------- automatic cleaning (clean.rs)

/// The compiler writes a day below 10 with a space in front.
const BUILD: &str = "Dec  1 2026";

#[test]
fn zones_and_build_dates_are_read() {
    use clean::{build_time, zone_seconds};
    for (zone, secs) in [
        ("UTC", 0),
        ("+07:00", 25_200),
        ("-03:30", -12_600),
        ("+0530", 19_800),
        ("+14", 50_400),
        (" +00:00\n", 0),
    ] {
        assert_eq!(zone_seconds(zone), Some(secs), "{zone}");
    }
    for bad in [
        "",
        "utc",
        "07:00",
        "+7",
        "+07:0",
        "+15:00",
        "+07:60",
        "+0a:00",
        "+07:00:00",
        "Asia/Ho_Chi_Minh",
    ] {
        assert_eq!(zone_seconds(bad), None, "{bad}");
    }
    // midnight of the day before the build
    assert_eq!(
        build_time("Dec 24 2026"),
        info::parse_date("2026-12-23T00:00:00").unwrap()
    );
    assert_eq!(build_time(BUILD), info::parse_date("2026-11-30T00:00:00").unwrap());
    assert_eq!(
        build_time("Mar  1 2028"),
        info::parse_date("2028-02-29T00:00:00").unwrap()
    );
    // not a date, or one before any clock is believed: the fixed floor (2025-01-01)
    let floor = info::parse_date("2025-01-01T00:00:00").unwrap();
    for bad in [
        "",
        "Dec 24",
        "Foo 24 2026",
        "Dec 32 2026",
        "Dec 24 1999",
        "Jan  1 2025",
        "2026-12-24",
    ] {
        assert_eq!(build_time(bad), floor, "{bad}");
    }
}

#[test]
fn auto_clean_removes_only_when_everything_is_certain() {
    let fs = MemFs::new();
    let t = trash(&fs);
    let zone = 7 * 3600;
    let utc = build_date() + 100 * DAY;
    let local = utc + zone;
    let put = |name: &str, clock: u32| {
        fs.add_file(&join(HOME, name), "x");
        fs.clock.set(clock);
        assert_eq!(t.trash(&join(HOME, name)), Ok(()));
    };
    put("old", local - clean::KEEP_DAYS * DAY - 1);
    put("edge", local - clean::KEEP_DAYS * DAY); // exactly 30 days: stays
    put("young", local - DAY);
    put("clock-unset", 0);
    put("before-build", clean::build_time(BUILD) - 1);
    put("future", local + 1);
    fs.add_file("/home/u/.trash/files/no-info", "x");
    let clock = |utc, zone| clean::Clock {
        utc,
        zone,
        build_date: BUILD,
    };

    // the setting is off; the clock is not set; the clock is before the build of this system
    assert_eq!(clean::auto_clean(&t, false, &clock(utc, "+07:00")), Ok(0));
    assert_eq!(clean::auto_clean(&t, true, &clock(0, "+07:00")), Ok(0));
    assert_eq!(
        clean::auto_clean(&t, true, &clock(clean::build_time(BUILD) - 8 * 3600, "+07:00")),
        Ok(0)
    );
    // the zone counts: seven hours earlier nothing is 30 days old yet
    assert_eq!(clean::auto_clean(&t, true, &clock(utc, "UTC")), Ok(0));
    assert_eq!(clean::auto_clean(&t, true, &clock(utc, "nonsense")), Ok(0)); // an unreadable zone is taken as UTC
    assert_eq!(t.list().len(), 7);

    assert_eq!(clean::auto_clean(&t, true, &clock(utc, "+07:00")), Ok(1));
    let mut left: Vec<String> = check_consistent(&fs).into_iter().map(|i| i.stored).collect();
    left.sort();
    assert_eq!(
        left,
        ["before-build", "clock-unset", "edge", "future", "no-info", "young"]
    );
    // running it again does nothing; one second later the item at the limit goes
    assert_eq!(clean::auto_clean(&t, true, &clock(utc, "+07:00")), Ok(0));
    assert_eq!(clean::auto_clean(&t, true, &clock(utc + 1, "+07:00")), Ok(1));
    // a failure is reported, not hidden
    fs.volume("/").read_only.set(true);
    assert_eq!(
        clean::auto_clean(&t, true, &clock(utc + 40 * DAY, "+07:00")),
        Err(TrashError::NoTrashOnVolume)
    );
}
