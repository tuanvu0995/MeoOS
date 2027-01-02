//! Host tests of meokit's path splitting, run by tools/test-input.sh.
#[path = "../sdk/rust/meokit/src/pathparts.rs"]
mod pathparts;
use pathparts::split_entry;

#[test]
fn the_folder_and_the_name() {
    for (path, folder, name) in [
        ("x", ".", "x"), ("x/", ".", "x"), ("x///", ".", "x"), (".a", ".", ".a"), ("..a", ".", "..a"), ("...", ".", "..."),
        ("a/b", "a", "b"), ("a//b//", "a", "b"), ("./x", ".", "x"), ("../x", "..", "x"), ("a/./b", "a/.", "b"),
        ("/x", "/", "x"), ("//x", "/", "x"), ("/tmp/", "/", "tmp"), ("/a/b", "/a", "b"), ("link/../x", "link/..", "x"),
    ] {
        assert_eq!(split_entry(path), Some((folder, name)), "{path}");
    }
}

#[test]
fn what_names_no_entry() {
    for path in ["", "/", "//", ".", "..", "./", "../", "a/.", "a/..", "a/./", "/.", "/..", "link/..//"] {
        assert_eq!(split_entry(path), None, "{path}");
    }
}
