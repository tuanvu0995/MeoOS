// Host test wrapper for what Files shows of a folder (run by tools/test-input.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/files_rules.rs"]
mod rules;
use rules::{below, check_name, display_name, drawn, is_hidden, moved_path, search_skips, tab_title, kind, sort_from_setting, sort_to_setting, Kind};

#[test]
fn hidden() {
    assert!(is_hidden(".profile"));
    assert!(!is_hidden("notes.md"));
}

#[test]
fn names_without_extensions() {
    assert_eq!(display_name("notes.md", false, true), "notes.md");
    assert_eq!(display_name("notes.md", false, false), "notes");
    assert_eq!(display_name("PHOTO.JPG", false, false), "PHOTO");
    assert_eq!(display_name("backup.tar.gz", false, false), "backup.tar");
    assert_eq!(display_name("version 1.2", false, false), "version 1.2"); // not a known extension
    assert_eq!(display_name("src.rs", true, false), "src.rs"); // a folder
    assert_eq!(display_name(".config.ini", false, false), ".config.ini"); // a hidden file
    assert_eq!(display_name("Makefile", false, false), "Makefile");
    assert_eq!(display_name("tệp ghi chú.txt", false, false), "tệp ghi chú");
}

#[test]
fn saved_sort_order() {
    for sort in [(0, false), (0, true), (1, false), (1, true)] {
        assert_eq!(sort_from_setting(sort_to_setting(sort), 2), sort);
    }
    assert_eq!(sort_from_setting(-1, 2), (0, false));
    assert_eq!(sort_from_setting(4, 2), (0, false));
}

#[test]
fn kinds() {
    assert_eq!(kind("Lake.JPG"), Kind::Picture);
    assert_eq!(kind("rain.flac"), Kind::Music);
    assert_eq!(kind("photos.zip"), Kind::Archive);
    assert_eq!(kind("backup.c3pkg"), Kind::Package);
    assert_eq!(kind("notes.md"), Kind::Text);
    assert_eq!(kind("Makefile"), Kind::Other);
    assert_eq!(kind(".zip"), Kind::Other); // a hidden file without an extension
}

#[test]
fn new_names() {
    assert_eq!(rules::numbered_name("New folder", "", 1), "New folder");
    assert_eq!(rules::numbered_name("New text file", ".txt", 2), "New text file (2).txt");
}

#[test]
fn names() {
    let ok = |n: &str| check_name("/root", n, 64, 128).is_ok();
    assert!(ok("notes.md") && ok("two words") && ok(".hidden"));
    assert!(!ok("") && !ok("  ") && !ok(".") && !ok("..") && !ok("a/b") && !ok("a\nb") && !ok("a\u{7f}"));
    assert!(ok(&"x".repeat(63)) && !ok(&"x".repeat(64)));
    assert!(check_name(&format!("/{}", "d".repeat(120)), "name.txt", 64, 128).is_err());
    assert_eq!(drawn("a\nb\tc"), "a?b?c");
}

#[test]
fn paths_below_a_folder() {
    assert_eq!(below("/home/u", "/home/u/a/b.txt"), Some("a/b.txt"));
    assert_eq!(below("/", "/a"), Some("a"));
    assert_eq!(below("/home/u", "/home/u"), None);
    assert_eq!(below("/home/u", "/home/user/a"), None);
}

#[test]
fn paths_follow_a_move() {
    assert_eq!(moved_path("/h/a", "/h/a", "/h/b").as_deref(), Some("/h/b"));
    assert_eq!(moved_path("/h/a/x/y", "/h/a", "/t/a2").as_deref(), Some("/t/a2/x/y"));
    assert_eq!(moved_path("/h/ab", "/h/a", "/h/b"), None);
}

#[test]
fn folders_a_search_does_not_enter() {
    let skips = |folder| search_skips(folder, "/home/u", ["/mnt/usb"]);
    for folder in ["/proc", "/dev", "/mnt/usb", "/home/u/.trash", "/mnt/x/.Trash-1000", "/mnt/x/.Trash"] {
        assert!(skips(folder), "{}", folder);
    }
    for folder in ["/home/u/proc", "/home/u/a/.trash", "/mnt", "/mnt/usbx", "/home/u/.config"] {
        assert!(!skips(folder), "{}", folder);
    }
}

#[test]
fn what_a_tab_is_called() {
    assert_eq!(tab_title("/home/u", "/home/u"), "Home");
    assert_eq!(tab_title("/", "/home/u"), "System");
    assert_eq!(tab_title("/", "/"), "Home");
    assert_eq!(tab_title("/mnt/Stick", "/home/u"), "Stick");
}

#[test]
fn only_the_home_folders_own_special_folders_have_an_icon() {
    use rules::home_folder;
    assert_eq!(home_folder("/home/a/Music", "/home/a"), Some("Music"));
    assert_eq!(home_folder("/home/a/Videos", "/home/a/"), Some("Videos"));
    for path in ["/home/a/old/Music", "/home/b/Music", "/home/ab/Music", "/Music", "/home/a/music", "/home/a/Desktop", "/home/a"] {
        assert_eq!(home_folder(path, "/home/a"), None, "{path}");
    }
    assert_eq!(home_folder("/Music", "/"), None);
    assert_eq!(home_folder("/Music", ""), None);
}
