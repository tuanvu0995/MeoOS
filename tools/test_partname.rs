// Host test wrapper for the names of temporary files (run by tools/test-input.sh).
extern crate alloc;
#[path = "../sdk/rust/meokit/src/partname.rs"]
mod partname;
use partname::part_name;

#[test]
fn hidden_beside_the_target() {
    assert_eq!(part_name("a.txt", 0), ".a.txt.part");
    assert_eq!(part_name("a.txt", 2), ".a.txt.2.part");
}

#[test]
fn long_names_are_cut_at_a_character() {
    for name in ["x".repeat(255), "é".repeat(127), format!("a{}", "€".repeat(84))] {
        let part = part_name(&name, 999);
        assert!(part.len() <= 255, "{} bytes", part.len());
        assert!(part.ends_with(".999.part"));
    }
}
