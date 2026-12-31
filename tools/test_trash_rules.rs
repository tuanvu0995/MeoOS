//! Host tests of what Files says and checks about the Trash (rust/c3apps/src/trash_rules.rs).
extern crate alloc;

#[path = "../rust/c3apps/src/trash_rules.rs"]
mod rules;

#[test]
fn dates() {
    assert_eq!(rules::date(None), "");
    assert_eq!(rules::date(Some(0)), "");
    assert_eq!(rules::date(Some(86_400)), "02 Jan 00:00");
    assert_eq!(rules::date(Some(1_798_117_320)), "24 Dec 13:02");
    assert_eq!(rules::date(Some(1_835_481_540)), "29 Feb 23:59");
    assert_eq!(rules::date(Some(1_835_481_600)), "01 Mar 00:00");
}

#[test]
fn locations() {
    assert_eq!(rules::location(Some("/home/meo/a.txt")), "/home/meo");
    assert_eq!(rules::location(Some("/a.txt")), "/");
    assert_eq!(rules::location(None), "Unknown");
}

#[test]
fn folders_that_hold_the_current_one() {
    assert!(rules::holds("/root/a", "/root/a"));
    assert!(rules::holds("/root/a", "/root/a/b"));
    assert!(!rules::holds("/root/a", "/root/ab"));
    assert!(!rules::holds("/root/a/b", "/root/a"));
}

#[test]
fn questions_and_outcomes() {
    assert_eq!(rules::delete_question("clip.wav", 1), "Delete clip.wav permanently?");
    assert_eq!(rules::delete_question("clip.wav", 3), "Delete 3 items permanently?");
    let say = |ok, failed| rules::outcome("Moved", "move", " to Trash", ok, "a", failed, "b: no");
    assert_eq!(say(1, 0), "Moved a to Trash");
    assert_eq!(say(3, 0), "Moved 3 items to Trash");
    assert_eq!(say(2, 1), "Cannot move b: no");
    assert_eq!(say(0, 2), "Cannot move 2 items, the first: b: no");
}
