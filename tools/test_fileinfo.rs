// Host test wrapper for what the Info window says (run by tools/test-input.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/fileinfo.rs"]
mod info;
#[path = "../sdk/rust/meokit/src/size.rs"]
#[allow(dead_code)]
mod size;
use size::short;
use info::*;

#[test]
fn kinds_and_sizes() {
    assert_eq!(kind_name("notes.md", false, false), "Markdown file");
    assert_eq!(kind_name("main.rs", false, false), "RS file");
    assert_eq!(kind_name("Makefile", false, false), "File");
    assert_eq!(kind_name("docs", true, false), "Folder");
    assert_eq!(kind_name("init", false, is_system("/system/init")), "System file");
    assert!(!is_system("/systems/x"));
    assert_eq!(size_text(1, short), "1 byte");
    assert_eq!(size_text(4198, short), "4.0K (4,198 bytes)");
    assert_eq!(thousands(1234567), "1,234,567");
}

#[test]
fn permissions() {
    assert_eq!((access_of(0o644 >> 6), access_of(0o644), access_of(0o600)), (0, 1, 2));
    assert_eq!(with_access(0o644, false, 1, false), 0o444);
    assert_eq!(with_access(0o755, true, 2, false), 0o711); // a program stays executable
    assert_eq!(with_access(0o755, true, 2, true), 0o700); // a folder that cannot be read cannot be entered
    assert_eq!(with_access(0o700, true, 1, true), 0o755);
}

#[test]
fn users() {
    let passwd = "root:x:0:0::/root:/bin/sh\nann:x:1000:1000::/home/ann:/bin/sh\n";
    assert_eq!(user_name(passwd, 1000), "ann");
    assert_eq!(user_name(passwd, 7), "7");
}

#[test]
fn counting_in_steps() {
    let tree = |p: &str| -> Option<Vec<Listed>> {
        let e = |n: &str, d: bool, s: u64| Listed { name: n.into(), is_dir: d, size: s };
        match p {
            "/a" => Some(vec![e("f", false, 10), e("b", true, 0), e("locked", true, 0)]),
            "/a/b" => Some(vec![e("g", false, 5)]),
            _ => None,
        }
    };
    let mut c = Count::default();
    c.folder("/a".into());
    let mut steps = 0;
    while !c.done() {
        c.step(tree);
        steps += 1;
    }
    assert_eq!((steps, c.files, c.folders, c.bytes, c.unread), (3, 2, 2, 15, 1));
    assert_eq!(c.contents(), "2 files, 2 folders, 1 not readable");
}

#[test]
fn a_loop_of_folders_ends() {
    let mut c = Count::default();
    c.folder("/loop".into());
    while !c.done() {
        c.step(|_| Some(vec![Listed { name: "again".into(), is_dir: true, size: 0 }]));
    }
    assert_eq!((c.folders, c.unread), (MAX_DEPTH as u64, 1));
}

#[test]
fn a_picture_has_rows_only_for_what_it_says() {
    let rows = picture_rows([("Taken", "2001:02:03 04:05:06"), ("Camera", ""), ("Lens", "\u{1}\n"), ("Focal", "35\u{7} mm")]);
    assert_eq!(rows, [("Taken", String::from("2001:02:03 04:05:06")), ("Focal", String::from("35 mm"))]);
    assert!(picture_rows([("Taken", "")]).is_empty());
}

#[test]
fn a_time_is_written_day_month_year() {
    assert_eq!(short_time("Fri Dec 18 10:53:02 +07 2026").as_deref(), Some("18 Dec 2026 10:53"));
    assert_eq!(short_time("Fri Dec 18"), None);
}

#[test]
fn a_list_shows_the_year_only_of_another_year() {
    let now = "Sun Dec 27 10:00:00 +07 2026";
    assert_eq!(list_time("Thu Dec 24 09:15:02 +07 2026", now).as_deref(), Some("24 Dec 09:15"));
    assert_eq!(list_time("Wed Dec 24 09:15:02 +07 2025", now).as_deref(), Some("24 Dec 2025"));
    assert_eq!(list_time("soon", now), None);
}
