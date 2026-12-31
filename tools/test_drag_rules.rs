// Host test wrapper for the rules of dropping files and of the pinned folders (run by tools/test-input.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/drag_rules.rs"]
mod rules;
use rules::*;

fn list(items: &[&str]) -> Vec<String> {
    items.iter().map(|s| String::from(*s)).collect()
}

fn on(sources: &[&str], into: &str, same: bool, ctrl: bool, shift: bool) -> Verdict {
    verdict(&list(sources), into, same, ctrl, shift)
}

#[test]
fn the_judgement_keeps_what_the_source_allows() {
    let drive = |p: &str| u32::from(p.starts_with("/mnt"));
    let held = Held { copy: false, shift: false, can_move: true, can_copy: true };
    let src = list(&["/a/f"]);
    assert_eq!(judge(&src, "/b", drive, held), Verdict::Move);
    assert_eq!(judge(&src, "/mnt/x", drive, held), Verdict::Copy);
    assert_eq!(judge(&src, "/b", drive, Held { can_move: false, ..held }), Verdict::Copy);
    assert_eq!(judge(&src, "/mnt/x", drive, Held { can_copy: false, ..held }), Verdict::Move);
}

#[test]
fn the_drive_and_the_keys_decide() {
    assert_eq!(on(&["/a/f"], "/b", true, false, false), Verdict::Move);
    assert_eq!(on(&["/a/f"], "/mnt", false, false, false), Verdict::Copy);
    assert_eq!(on(&["/a/f"], "/b", true, true, false), Verdict::Copy);
    assert_eq!(on(&["/a/f"], "/mnt", false, false, true), Verdict::Move);
}

#[test]
fn itself_and_its_own_folder_are_refused() {
    assert_eq!(on(&["/a/d"], "/a/d", true, false, false), Verdict::Refused);
    assert_eq!(on(&["/a/d"], "/a/d/e", true, true, false), Verdict::Refused);
    assert_eq!(on(&["/a/d"], "/a/de", true, false, false), Verdict::Move);
    assert_eq!(on(&["/a/f", "/a/g"], "/a", true, false, false), Verdict::Refused);
    assert_eq!(on(&["/a/f", "/a/g"], "/a", true, false, true), Verdict::Refused);
    // Ctrl on its own folder makes a second one
    assert_eq!(on(&["/a/f"], "/a", true, true, false), Verdict::Copy);
    assert_eq!(on(&["/a/f", "/b/g"], "/a", true, false, false), Verdict::Move);
}

#[test]
fn paths_from_another_program_are_checked() {
    for bad in ["", "/", "a/b", "/a/../b", "/a/./b", "/a//b", "/a/", "/a\0b"] {
        assert!(!acceptable(bad), "{:?}", bad);
        assert_eq!(on(&[bad], "/c", true, false, false), Verdict::Refused);
    }
    assert!(acceptable("/a/.hidden/..x"));
}

#[test]
fn between_is_the_outer_quarters_of_a_row() {
    assert_eq!(between(0, 24), Some(false));
    assert_eq!(between(5, 24), Some(false));
    assert_eq!(between(6, 24), None);
    assert_eq!(between(17, 24), None);
    assert_eq!(between(18, 24), Some(true));
}

#[test]
fn pins_keep_their_order_and_limit() {
    let mut pins = Vec::new();
    assert!(pin(&mut pins, "/a", 0) && pin(&mut pins, "/b", 9) && pin(&mut pins, "/c", 1));
    assert_eq!(pins, list(&["/a", "/c", "/b"]));
    // pinning again moves the row
    assert!(pin(&mut pins, "/a", 3));
    assert_eq!(pins, list(&["/c", "/b", "/a"]));
    for i in 0..40 {
        pin(&mut pins, &format!("/p{}", i), 99);
    }
    assert_eq!(pins.len(), PIN_MAX);
    assert!(!pin(&mut pins, "/more", 0));
    assert!(pin(&mut pins, "/b", 0), "a pinned folder still moves in a full list");
    assert!(!pin(&mut pins, "relative", 0));
}

#[test]
fn pins_follow_renames_and_leave_with_the_folder() {
    let mut pins = list(&["/a/d", "/a/d/e", "/a/dx", "/b"]);
    assert!(renamed(&mut pins, "/a/d", "/c/d"));
    assert_eq!(pins, list(&["/c/d", "/c/d/e", "/a/dx", "/b"]));
    assert!(renamed(&mut pins, "/b", "/c/d"));
    assert_eq!(pins, list(&["/c/d", "/c/d/e", "/a/dx"]));
    assert!(removed(&mut pins, "/c/d"));
    assert_eq!(pins, list(&["/a/dx"]));
    assert!(!removed(&mut pins, "/nowhere"));
}

#[test]
fn a_damaged_file_gives_what_can_be_read() {
    assert_eq!(parse(""), Vec::<String>::new());
    assert_eq!(parse("/a\nnot a path\n\n/a\n/b/../c\n/d"), list(&["/a", "/d"]));
    assert_eq!(parse(&"\u{fffd}\u{1}\n".repeat(3)), Vec::<String>::new());
    let pins = list(&["/a", "/b c"]);
    assert_eq!(parse(&format_pins(&pins)), pins);
}
