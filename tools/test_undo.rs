// Host test wrapper for the list of undo steps (run by tools/test-input.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/undo.rs"]
mod undo;
use undo::*;

fn ident(number: Option<u64>, size: u64) -> Ident {
    Ident { drive: 0, number, is_dir: false, is_link: false, size }
}

fn step(name: &str) -> Step {
    vec![Change { before: Place::Path(format!("/a/{name}")), after: Place::Path(format!("/b/{name}")), ident: ident(Some(3), 1) }]
}

#[test]
fn the_list_keeps_twenty_steps_and_a_new_one_clears_redo() {
    let mut h = History::default();
    assert!(!h.can(Way::Undo) && !h.can(Way::Redo));
    h.record(Vec::new());
    assert!(!h.can(Way::Undo));
    for i in 0..25 {
        h.record(step(&i.to_string()));
    }
    for i in (5..25).rev() {
        let s = h.take(Way::Undo).unwrap();
        assert_eq!(s, step(&i.to_string()));
        h.give(Way::Undo, s);
    }
    assert!(!h.can(Way::Undo) && h.can(Way::Redo));
    let s = h.take(Way::Redo).unwrap();
    h.give(Way::Redo, s);
    assert!(h.can(Way::Undo));
    h.record(step("new"));
    assert!(!h.can(Way::Redo));
}

#[test]
fn nothing_else_runs_while_a_step_does_and_a_new_action_still_clears_redo() {
    let mut h = History::default();
    h.record(step("a"));
    h.record(step("b"));
    let s = h.take(Way::Undo).unwrap();
    assert!(!h.can(Way::Undo) && h.take(Way::Undo).is_none());
    h.record(step("c"));
    h.give(Way::Undo, s);
    assert!(!h.can(Way::Redo));
    assert_eq!(h.take(Way::Undo).unwrap(), step("c"));
}

#[test]
fn an_item_is_the_same_by_its_number_or_without_one_by_its_size() {
    assert!(ident(Some(3), 1).same(&ident(Some(3), 9)));
    assert!(!ident(Some(3), 1).same(&ident(Some(4), 1)));
    assert!(!ident(Some(3), 1).same(&ident(None, 1)));
    assert!(ident(None, 1).same(&ident(None, 1)));
    assert!(!ident(None, 1).same(&ident(None, 2)));
    assert!(!ident(Some(3), 1).same(&Ident { drive: 1, ..ident(Some(3), 1) }));
    assert!(!ident(Some(3), 1).same(&Ident { is_dir: true, ..ident(Some(3), 1) }));
}

#[test]
fn undo_goes_back_and_redo_again() {
    let mut c = Change { before: Place::Gone, after: Place::Path("/a".into()), ident: ident(None, 0) };
    assert_eq!(c.ends(Way::Undo), (&Place::Path("/a".into()), &Place::Gone));
    let trash = Place::Trash { volume: "/".into(), stored: "a".into() };
    c.arrived(Way::Undo, trash.clone(), c.ident);
    assert_eq!(c.ends(Way::Redo), (&trash, &Place::Path("/a".into())));
}
