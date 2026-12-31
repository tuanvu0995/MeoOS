// Host tests of the pure parts of the Display page (rust/c3apps/src/apps/prefs/display_rules.rs).
#[path = "../rust/c3apps/src/apps/prefs/display_rules.rs"]
mod display_rules;
use display_rules::*;

fn percents(real: (i32, i32)) -> Vec<i32> {
    offered(real).map(|(p, _)| p).collect()
}

#[test]
fn sizes_by_screen() {
    assert_eq!(percents((1920, 1080)), [90, 100, 125, 150]);
    assert_eq!(percents((1280, 800)), [90, 100, 125]);
    assert_eq!(percents((800, 600)), [90, 100]);
    assert_eq!(percents((640, 480)), [100]);
}

#[test]
fn logical_size_is_rounded_down() {
    assert_eq!(logical((1920, 1080), 125), (1536, 864));
    assert_eq!(logical((1366, 768), 125), (1092, 614));
    assert_eq!(logical((1920, 1080), 90), (2133, 1200));
}

#[test]
fn the_setting() {
    assert_eq!(chosen(125, (1920, 1080)), 125);
    assert_eq!(chosen(150, (1280, 800)), 100);
    assert_eq!(chosen(110, (1920, 1080)), 100);
}
