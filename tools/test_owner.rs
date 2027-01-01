// Host test wrapper for the events of a window under a question and the queue of launches (run by
// tools/test-input.sh).
extern crate alloc;
#[path = "../sdk/rust/meokit/src/owner.rs"]
mod owner;
use owner::{route, OpenQueue, Route};

#[test]
fn routing() {
    assert_eq!(route(7), Route::Close);
    assert_eq!(route(14), Route::Keep);
    for kind in [10, 16, 23] {
        assert_eq!(route(kind), Route::Redraw, "{kind}");
    }
    for kind in [8, 13, 22] {
        assert_eq!(route(kind), Route::Apply, "{kind}");
    }
    // characters, keys, the pointer, the wheel and menu choices never reach the owner
    for kind in [1, 2, 3, 4, 5, 6, 9] {
        assert_eq!(route(kind), Route::Drop, "{kind}");
    }
}

#[test]
fn launches_in_order_one_per_frame() {
    let mut q = OpenQueue::default();
    q.push("a");
    q.push("b");
    q.begin_frame();
    assert_eq!(q.take(), Some("a"));
    assert_eq!(q.take(), None);
    assert!(q.end_frame());
    q.push("c");
    q.begin_frame();
    assert_eq!(q.take(), Some("b"));
    assert!(q.end_frame());
    q.begin_frame();
    assert_eq!(q.take(), Some("c"));
    assert!(!q.end_frame());
}

#[test]
fn a_launch_no_frame_read_does_not_hold_the_next() {
    let mut q = OpenQueue::default();
    q.push(1);
    q.push(2);
    q.begin_frame();
    assert!(q.end_frame());
    q.begin_frame();
    assert_eq!(q.take(), Some(2));
}
