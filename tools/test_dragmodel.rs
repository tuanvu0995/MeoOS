// Host test wrapper for the arithmetic of drag and drop (run by tools/test-input.sh).
extern crate alloc;
#[path = "../sdk/rust/meokit/src/dragmodel.rs"]
mod model;
use model::*;
use std::rc::Rc;

fn arm(collapse: bool) -> Arm {
    Arm { widget: 7, index: 3, x: 100, y: 50, collapse }
}

#[test]
fn a_press_becomes_a_drag_after_four_pixels() {
    assert_eq!(arm(false).step(103, 47, true), Step::Wait);
    assert_eq!(arm(false).step(104, 50, true), Step::Start(3));
    assert_eq!(arm(false).step(100, 46, true), Step::Start(3));
}

#[test]
fn a_release_collapses_only_a_kept_selection() {
    assert_eq!(arm(true).step(101, 50, false), Step::Release(Some(3)));
    assert_eq!(arm(false).step(101, 50, false), Step::Release(None));
    assert!(keeps_selection(true, 2));
    assert!(!keeps_selection(true, 1));
    assert!(!keeps_selection(false, 4));
}

#[test]
fn the_plate_names_one_item_and_counts_several() {
    assert_eq!(label("/root/report.pdf", 1), "report.pdf");
    assert_eq!(label("/root/docs/", 1), "docs");
    assert_eq!(label("/a", 3), "3 items");
    assert_eq!(label("/root/abcdefghijklmnopqrstuvwxyz.txt", 1), "abcdefghijklmnopqrs\u{2026}");
    let wide = label(&"\u{4e00}".repeat(30), 1);
    assert!(wide.len() <= 47 && wide.ends_with('\u{2026}'), "{}", wide);
}

#[test]
fn a_list_scrolls_near_its_edges() {
    assert_eq!(edge_scroll(105, 100, 200, 10), -10);
    assert_eq!(edge_scroll(200, 100, 200, 10), 0);
    assert_eq!(edge_scroll(295, 100, 200, 10), 10);
    assert_eq!(edge_scroll(99, 100, 200, 10), 0);
    assert_eq!(edge_scroll(300, 100, 200, 10), 0);
}

#[test]
fn a_stay_is_told_once() {
    let at = (10, 10);
    let mut d = Dwell::default();
    assert_eq!(d.held(800, 0, at), Held::No);
    d.on(Some((1, 2)), 1000);
    assert_eq!(d.held(800, 1300, at), Held::In(500));
    d.on(Some((1, 2)), 1500);
    assert_eq!(d.held(800, 1800, at), Held::Now);
    assert_eq!(d.held(800, 2600, at), Held::No);
}

#[test]
fn a_resting_pointer_opens_one_folder_only() {
    let mut d = Dwell::default();
    d.on(Some((1, 0)), 0);
    assert_eq!(d.held(800, 800, (10, 10)), Held::Now);
    // the folder opened: another one stands under the pointer, which has not moved
    d.on(Some((2, 0)), 800);
    assert_eq!(d.held(800, 5000, (10, 10)), Held::No);
    assert_eq!(d.held(800, 5000, (13, 7)), Held::No);
    // four pixels: the stay counts from now
    assert_eq!(d.held(800, 6000, (14, 10)), Held::In(800));
    assert_eq!(d.held(800, 6800, (14, 10)), Held::Now);
}

#[test]
fn every_name_keeps_its_own_descriptor() {
    let fds: Vec<_> = (0..3).map(|i| Some(Rc::new(i))).collect();
    let middle = Rc::downgrade(fds[1].as_ref().unwrap());
    let items = pair(b"a\0\xff\0c\0", fds);
    let got: Vec<(&str, i32)> = items.iter().map(|(name, fd)| (*name, **fd.as_ref().unwrap())).collect();
    assert_eq!(got, [("a", 0), ("c", 2)]);
    assert!(middle.upgrade().is_none(), "the descriptor of the left-out name stays open");
    // an empty name is left out the same way; a name without a descriptor stays
    let items = pair(b"\0b\0c\0", vec![Some(0), Some(1)]);
    assert_eq!(items, [("b", Some(1)), ("c", None)]);
}
