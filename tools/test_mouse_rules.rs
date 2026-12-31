// Host test for the sliders of the Mouse page (rust/c3apps/src/apps/prefs/mouse_rules.rs). Run by tools/test-input.sh.
#[path = "../rust/c3apps/src/apps/prefs/mouse_rules.rs"]
mod mouse_rules;
use mouse_rules::*;

#[test]
fn ends_and_middle() {
    for r in [SPEED, SCROLL, DOUBLE_MS] {
        assert_eq!((r.value(0), r.value(50), r.value(100)), (r.0, r.1, r.2));
        assert_eq!((r.place(r.0 - 5), r.place(r.2 + 5)), (0, 100));
    }
    assert_eq!(SPEED.place(100), 50);
}

#[test]
fn a_slider_stays_where_it_was_put() {
    for r in [SPEED, SCROLL, DOUBLE_MS] {
        for p in 0..=100 {
            assert_eq!(r.place(r.value(p)), p);
        }
    }
}
