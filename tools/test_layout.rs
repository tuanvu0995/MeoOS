// Host test wrapper for the arithmetic of rows, columns and grids (run by tools/test-input.sh).
extern crate alloc;
#[path = "../sdk/rust/meokit/src/layoutmodel.rs"]
mod layoutmodel;
use layoutmodel::{flex_share, wrap};

const GAP: i32 = 4;

/// What the widgets of the given widths take of a row, a gap after each included.
fn fixed(widths: &[i32]) -> i32 {
    widths.iter().map(|w| w + GAP).sum()
}

#[test]
fn an_input_between_buttons_leaves_them_their_room() {
    let (before, after) = ([28, 28], [60, 80]);
    let w = flex_share(500, GAP, 1, fixed(&before) + fixed(&after)).unwrap();
    assert_eq!(fixed(&before) + w + GAP + fixed(&after) - GAP, 500, "the last button ends where the row ends");
}

#[test]
fn a_narrow_row_shrinks_the_input() {
    assert_eq!(flex_share(200, GAP, 1, fixed(&[60, 80])), Some(52));
}

#[test]
fn two_rows_are_shared_out_by_their_own_widgets() {
    let first = flex_share(400, GAP, 1, fixed(&[60])).unwrap();
    let second = flex_share(400, GAP, 2, fixed(&[60, 80])).unwrap();
    assert_eq!((first, second), (336, 124));
}

#[test]
fn a_row_not_laid_out_yet_has_no_share() {
    assert_eq!(flex_share(400, GAP, 0, 0), None);
}

#[test]
fn text_wraps_at_spaces() {
    assert_eq!(wrap("This cannot be undone.", 42), ["This cannot be undone."]);
    assert_eq!(wrap("one two three", 7), ["one two", "three"]);
    assert_eq!(wrap("one two three", 8), ["one two", "three"]);
    assert_eq!(wrap("", 10), Vec::<&str>::new());
    assert_eq!(wrap("a\nb", 10), ["a", "b"]);
}

#[test]
fn a_word_longer_than_the_line_is_cut_at_a_character() {
    assert_eq!(wrap("/home/meo/é€é€é€é€", 6), ["/home/", "meo/é€", "é€é€é€"]);
    for line in wrap("x y zzzzzzzzzzzzzzzzzzzz w", 5) {
        assert!(line.chars().count() <= 5, "{:?}", line);
    }
}
