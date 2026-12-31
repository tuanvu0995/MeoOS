//! Host tests for the trash: reading the info file, against the text the kernel writes (run by
//! tools/test-trash.sh).

use super::memfs::*;
use super::*;

#[test]
fn info_round_trip() {
    // test data in Vietnamese and Japanese: paths are UTF-8 and must survive the escaping
    for path in [
        "/home/u/a.txt",
        "/home/u/my file (1).txt",
        "/home/u/t\u{e0}i li\u{1ec7}u/b\u{e1}o c\u{e1}o.md",
        "docs/\u{65e5}\u{672c}",
        "/a%20b/100%",
        "/x\ny=z",
    ] {
        for date in [0, 1, build_date(), 951_782_400, u32::MAX] {
            let text = info_text(path, date);
            assert!(text.is_ascii() && text.lines().count() == 3, "{text:?}");
            assert_eq!(info::parse(text.as_bytes()), (Some(String::from(path)), Some(date)));
        }
    }
}

#[test]
fn info_as_the_kernel_writes_it() {
    // the exact bytes tools/test_trashinfo.c expects from lib/trashinfo.c
    let text = "[Trash Info]\nPath=/home/u/my%20file.txt\nDeletionDate=2026-12-24T09:04:58\n";
    let date = info::parse_date("2026-12-24T09:04:58").unwrap();
    assert_eq!(
        info::parse(text.as_bytes()),
        (Some(String::from("/home/u/my file.txt")), Some(date))
    );
    assert_eq!(info_text("/home/u/my file.txt", date), text);
}

#[test]
fn dates() {
    for (text, secs) in [
        ("1970-01-01T00:00:00", 0),
        ("2000-02-29T00:00:00", 951_782_400),
        ("2025-01-01T00:00:00", 1_735_689_600), // TIME_MIN_SANE in include/clock.h
        ("2100-01-01T00:00:00", 4_102_444_800), // TIME_MAX_SANE
        ("2106-02-07T06:28:15", u32::MAX),
    ] {
        assert_eq!(info::parse_date(text), Some(secs), "{text}");
        assert_eq!(format_date(secs), text);
    }
    for bad in [
        "",
        "2026-12-24",
        "2026-12-24 09:04:58",
        "2026-12-24T09:04:5",
        "2026-13-01T00:00:00",
        "2026-02-29T00:00:00",
        "2100-02-29T00:00:00",
        "2026-04-31T00:00:00",
        "2026-12-24T24:00:00",
        "2026-12-24T09:60:00",
        "1969-12-31T23:59:59",
        "2106-02-07T06:28:16",
        "9999-01-01T00:00:00",
        "2026-1x-24T09:04:58",
        "+026-12-24T09:04:58",
    ] {
        assert_eq!(info::parse_date(bad), None, "{bad}");
    }
}

#[test]
fn info_damage_is_tolerated() {
    let p = |s: &str| info::parse(s.as_bytes());
    let date = info::parse_date("2026-12-24T09:04:58");
    assert_eq!(p(""), (None, None));
    assert_eq!(p("Path=/a\nDeletionDate=2026-12-24T09:04:58\n"), (None, None)); // no header
    assert_eq!(p("[Trash Info]\n"), (None, None));
    assert_eq!(p("[Trash Info]\nPath=/a\n"), (Some(String::from("/a")), None));
    assert_eq!(p("[Trash Info]\nDeletionDate=2026-12-24T09:04:58\n"), (None, date));
    assert_eq!(p("[Trash Info]\nPath=/a%2\nDeletionDate=yesterday\n"), (None, None)); // broken escape, broken date
    assert_eq!(p("[Trash Info]\nPath=/a%ZZ\n").0, None);
    assert_eq!(p("[Trash Info]\nPath=/a%FF\n").0, None); // not UTF-8
    assert_eq!(p("[Trash Info]\nPath=\n").0, None);
    // other keys, another order, CR LF, no last newline; of a repeated key the first counts
    assert_eq!(
        p("[Trash Info]\r\nX-Other=1\r\nDeletionDate=2026-12-24T09:04:58\r\nPath=/a\r\nPath=/b"),
        (Some(String::from("/a")), date)
    );
    assert_eq!(info::parse(&[0xff, 0xfe, 0x00]), (None, None));
}
