// Host test wrapper for the list of a window's tabs (run by tools/test-input.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/tablist.rs"]
mod tablist;
use tablist::Tabs;

fn shown(t: &mut Tabs<char>) -> (String, usize) {
    ((0..t.len()).filter_map(|i| t.get(i)).collect(), t.active())
}

fn abc() -> Tabs<char> {
    let mut t = Tabs::new('a');
    t.open('b', false);
    t.open('c', false);
    t
}

#[test]
fn a_new_tab_goes_right_of_the_shown_one() {
    let mut t = abc();
    assert_eq!(shown(&mut t), ("abc".into(), 2));
    assert!(t.select(0));
    t.open('d', true);
    assert_eq!(shown(&mut t), ("adbc".into(), 0));
    t.open('e', false);
    assert_eq!(shown(&mut t), ("aedbc".into(), 1));
    assert!(!t.select(1) && !t.select(9));
}

#[test]
fn closing_keeps_a_tab_shown() {
    let mut t = abc();
    assert!(!t.close(0));
    assert_eq!(shown(&mut t), ("bc".into(), 1));
    assert!(t.close(1));
    assert_eq!(shown(&mut t), ("b".into(), 0));
    assert!(!t.close(0));
    assert_eq!(t.len(), 1);
    let mut t = abc();
    t.select(1);
    assert!(t.close(1));
    assert_eq!(shown(&mut t), ("ac".into(), 1));
}

#[test]
fn moving_keeps_the_same_tab_shown() {
    for shown_tab in 0..4 {
        for from in 0..4 {
            for to in 0..4 {
                let mut t = abc();
                t.open('d', false);
                t.select(shown_tab);
                let name = *t.current();
                t.move_to(from, to);
                assert_eq!(*t.current(), name, "shown {shown_tab}, {from} to {to}");
            }
        }
    }
}

#[test]
fn the_ends_meet_and_there_is_a_limit() {
    let mut t = abc();
    assert_eq!((t.neighbour(true), t.neighbour(false)), (0, 1));
    for _ in 0..40 {
        t.open('x', true);
    }
    assert!(t.is_full() && t.len() == Tabs::<char>::MAX);
    assert!(!t.open('y', false));
}
