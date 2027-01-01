// Host test of the names fs::Folder takes (run by tools/test-input.sh).
#[path = "../sdk/rust/meokit/src/entryname.rs"]
mod entryname;
use entryname::is_entry_name;

#[test]
fn nothing_that_leads_out_of_the_folder() {
    for bad in ["", ".", "..", "/", "a/b", "../x", "/etc", "a/", "a\0b"] {
        assert!(!is_entry_name(bad), "{:?} was taken", bad);
    }
    for good in ["a", ".hidden", "..two", "x.y", "name with spaces", "..."] {
        assert!(is_entry_name(good), "{:?} was refused", good);
    }
}
