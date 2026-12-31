// Host test wrapper for find and replace (run by tools/test-input.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/find.rs"]
mod find;
use find::Query;

fn q(text: &str) -> Query {
    Query::new(text, false, false).unwrap()
}

fn replaced(query: &Query, hay: &str, with: &str) -> (String, usize) {
    match query.replace_all(hay, with) {
        Some((a, b, new, n)) => (format!("{}{}{}", &hay[..a], new, &hay[b..]), n),
        None => (hay.to_string(), 0),
    }
}

#[test]
fn empty_and_missing() {
    assert!(Query::new("", false, false).is_none());
    assert_eq!(q("x").next("abc", 0), None);
    assert_eq!(q("x").next("", 0), None);
    assert_eq!(q("x").previous("abc", 3), None);
    assert_eq!(q("x").replace_all("abc", "y"), None);
    assert_eq!(q("abcd").next("abc", 0), None);
}

#[test]
fn start_end_and_both_ways() {
    let hay = "ab cd ab";
    assert_eq!(q("ab").next(hay, 0), Some((0, 2)));
    assert_eq!(q("ab").next(hay, 1), Some((6, 8)));
    assert_eq!(q("ab").next(hay, 8), None);
    assert_eq!(q("ab").next(hay, 99), None);
    assert_eq!(q("ab").previous(hay, 8), Some((6, 8)));
    assert_eq!(q("ab").previous(hay, 6), Some((0, 2)));
    assert_eq!(q("ab").previous(hay, 0), None);
}

#[test]
fn overlapping_text() {
    assert_eq!(q("aa").next("aaaa", 1), Some((1, 3)));
    assert_eq!(replaced(&q("aa"), "aaaaa", "b"), ("bba".to_string(), 2));
}

#[test]
fn a_replacement_that_holds_the_search_text() {
    assert_eq!(replaced(&q("a"), "banana", "aa"), ("baanaanaa".to_string(), 3));
    assert_eq!(replaced(&q("an"), "banana", ""), ("ba".to_string(), 2));
}

#[test]
fn case_and_words() {
    let cased = Query::new("Ab", true, false).unwrap();
    assert_eq!(cased.next("ab AB Ab", 0), Some((6, 8)));
    assert_eq!(cased.previous("Ab ab", 5), Some((0, 2)));
    assert_eq!(q("Ab").next("ab AB", 1), Some((3, 5)));
    let word = Query::new("is", false, true).unwrap();
    assert_eq!(word.next("this is_ is.", 0), Some((9, 11)));
    assert_eq!(word.previous("is this", 7), Some((0, 2)));
    assert!(word.is_match("a is b", 2, 4) && !word.is_match("this", 2, 4));
    let exact = Query::new("is", true, true).unwrap();
    assert_eq!(exact.next("this IS is", 0), Some((8, 10)));
}

#[test]
fn letters_outside_ascii() {
    let hay = "Tiếng VIỆT, tiếng việt";
    assert_eq!(q("việt").next(hay, 0).map(|(a, b)| &hay[a..b]), Some("VIỆT"));
    assert_eq!(replaced(&q("TIẾNG"), hay, "x"), ("x VIỆT, x việt".to_string(), 2));
    assert_eq!(q("ệ").previous(hay, hay.len()).map(|(a, b)| &hay[a..b]), Some("ệ"));
    let word = Query::new("Vi", false, true).unwrap();
    assert_eq!(word.next("việt", 0), None); // "ệ" is a letter
    // not a character boundary
    assert!(!q("t").is_match("ế t", 1, 2));
}

#[test]
fn which_of_how_many() {
    assert_eq!(q("ab").tally("ab xx ab", 6, 99), (2, 2));
    assert_eq!(q("ab").tally("ab xx ab", 1, 99), (0, 2));
    assert_eq!(q("a").tally("aaaa", 3, 3), (0, 3));
}
