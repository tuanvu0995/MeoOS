//! Syntax, leftmost-longest matching, groups, and the bounds on hostile patterns.

use posixre::{Regex, Syntax};

fn re(pattern: &str, extended: bool) -> Regex {
    Regex::new(pattern, Syntax { extended, ignore_case: false }).unwrap_or_else(|e| panic!("{pattern}: {}", e.message()))
}

fn found(pattern: &str, extended: bool, text: &str) -> Option<String> {
    re(pattern, extended).find(text.as_bytes()).map(|m| text[m.start()..m.end()].to_string())
}

fn groups(pattern: &str, extended: bool, text: &str) -> Vec<Option<String>> {
    let r = re(pattern, extended);
    let m = r.find(text.as_bytes()).unwrap_or_else(|| panic!("{pattern} does not match {text}"));
    (1..4).map(|i| m.group(i).map(|(a, b)| text[a..b].to_string())).collect()
}

#[test]
fn literals_dot_star_and_anchors() {
    assert_eq!(found("b.d", false, "abcde").as_deref(), Some("bcd"));
    assert_eq!(found("ab*c", false, "xabbbc").as_deref(), Some("abbbc"));
    assert_eq!(found("^ab", false, "cab"), None);
    assert_eq!(found("ab$", false, "abab").map(|_| ()), Some(()));
    assert_eq!(re("ab$", false).find(b"abab").unwrap().start(), 2);
    assert_eq!(found("a^b$c", false, "a^b$c").as_deref(), Some("a^b$c"));
    assert_eq!(found("*a", false, "x*a").as_deref(), Some("*a"));
    assert_eq!(found("^*", false, "*").as_deref(), Some("*"));
    assert_eq!(found("", false, "abc").as_deref(), Some(""));
    assert_eq!(found("x*", false, "abc").as_deref(), Some(""));
}

#[test]
fn basic_and_extended_operators() {
    for (basic, extended) in [(r"a\+b\?c", "a+b?c"), (r"\(ab\)\{2,3\}", "(ab){2,3}"), (r"x\|y", "x|y")] {
        for text in ["aaabc", "ac", "ababab", "zzy", "nothing"] {
            assert_eq!(found(basic, false, text), found(extended, true, text), "{extended} on {text}");
        }
    }
    assert_eq!(found("a+b", false, "a+b").as_deref(), Some("a+b"));
    assert_eq!(found("(a)|{1}", false, "(a)|{1}").as_deref(), Some("(a)|{1}"));
    assert_eq!(found(r"a\+b", true, "a+b").as_deref(), Some("a+b"));
    assert_eq!(found("a{2}", true, "caaat").as_deref(), Some("aa"));
    assert_eq!(found("a{,2}", true, "aaa").as_deref(), Some("aa"));
    assert_eq!(found("a{2,}", true, "aaaa").as_deref(), Some("aaaa"));
    assert_eq!(found("(a|b)*c", true, "xxababc").as_deref(), Some("ababc"));
    assert_eq!(found("^(a|bc)+$", true, "abcbca").as_deref(), Some("abcbca"));
}

#[test]
fn the_longest_of_the_leftmost_matches() {
    assert_eq!(found("a|ab|abc", true, "xabcd").as_deref(), Some("abc"));
    assert_eq!(found("abcd|bc", true, "abcd").as_deref(), Some("abcd"));
    assert_eq!(found("bc|abcd", true, "abce").as_deref(), Some("bc"));
    assert_eq!(found("x*|yy", true, "yy").as_deref(), Some("yy"));
}

#[test]
fn classes() {
    assert_eq!(found("[a-c]*", false, "cabd").as_deref(), Some("cab"));
    assert_eq!(found("[^a-c]", false, "abcd").as_deref(), Some("d"));
    assert_eq!(found("[]a]*", false, "]a]b").as_deref(), Some("]a]"));
    assert_eq!(found("[a-]*", false, "-a-b").as_deref(), Some("-a-"));
    assert_eq!(found("[[:digit:]]+", true, "ab123c").as_deref(), Some("123"));
    assert_eq!(found("[^[:space:][:punct:]]+", true, " ,.hi there").as_deref(), Some("hi"));
    assert_eq!(found(r"[\t ]+", true, "a \t b").as_deref(), Some(" \t "));
    assert_eq!(found(r"\w\+", false, "  foo_1 bar").as_deref(), Some("foo_1"));
    assert_eq!(found(r"\s\S", false, "ab cd").as_deref(), Some(" c"));
}

#[test]
fn word_assertions() {
    assert_eq!(re(r"\<the\>", false).find(b"other the them").unwrap().start(), 6);
    assert_eq!(re(r"\bcat", false).find(b"concat cat").unwrap().start(), 7);
    assert_eq!(found(r"\Bcat", false, "concat").as_deref(), Some("cat"));
}

#[test]
fn groups_are_reported() {
    assert_eq!(groups(r"\([a-z]*\)=\([0-9]*\)", false, "key=42;"), [Some("key".into()), Some("42".into()), None]);
    assert_eq!(groups("(a+)(b+)?c", true, "aac"), [Some("aa".into()), None, None]);
    assert_eq!(groups("((a)b)*", true, "abab"), [Some("ab".into()), Some("a".into()), None]);
    assert_eq!(groups("(.*)/(.*)", true, "a/b/c"), [Some("a/b".into()), Some("c".into()), None]);
}

#[test]
fn whole_utf8_characters() {
    assert_eq!(found("t.i", false, "tôi").as_deref(), Some("tôi"));
    assert_eq!(found("[à-ỹ]+", true, "xin chào").as_deref(), Some("à"));
    assert_eq!(found("ô*", false, "ôôx").as_deref(), Some("ôô"));
    let r = re("a.c", false);
    assert!(r.is_match(b"a\xffc"), "a byte that is not UTF-8 is one character");
}

#[test]
fn ignoring_case() {
    let syntax = Syntax { extended: true, ignore_case: true };
    for (pattern, text) in [("abc", "xABCx"), ("[a-z]+", "HELLO"), ("Đ", "đ")] {
        assert!(Regex::new(pattern, syntax).unwrap().is_match(text.as_bytes()), "{pattern} {text}");
    }
}

#[test]
fn all_matches() {
    let spans = |p: &str, t: &str| -> Vec<(usize, usize)> {
        re(p, true).find_all(t.as_bytes()).iter().map(|m| (m.start(), m.end())).collect()
    };
    assert_eq!(spans("a", "banana"), [(1, 2), (3, 4), (5, 6)]);
    assert_eq!(spans("x*", "abc"), [(0, 0), (1, 1), (2, 2), (3, 3)]);
    assert_eq!(spans("b*", "abc"), [(0, 0), (1, 2), (3, 3)]);
    assert_eq!(spans("^a", "aaa"), [(0, 1)]);
}

#[test]
fn errors() {
    for (pattern, extended) in [
        ("[a", false), (r"\(a", false), ("a)", true), ("(a", true), (r"a\{2", false), ("a{3,1}", true),
        ("*", true), (r"\", false), ("[z-a]", false), ("[[:nope:]]", false), (r"\(a\)\1", false), ("a{999}", true),
    ] {
        assert!(Regex::new(pattern, Syntax { extended, ignore_case: false }).is_err(), "{pattern}");
    }
}

#[test]
fn hostile_patterns_stay_bounded() {
    let deep = "(".repeat(100) + &")".repeat(100);
    let huge = "((a{255}){255}){255}";
    for pattern in [deep.as_str(), huge] {
        assert!(Regex::new(pattern, Syntax { extended: true, ignore_case: false }).is_err());
    }
    // exponential for a backtracking matcher
    let text = "a".repeat(20_000) + "!";
    let started = std::time::Instant::now();
    for pattern in ["(a*)*b", "(a|a)*b", "(a|aa)+$", "a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?aaaaaaaaaaaaaaaab"] {
        assert!(!re(pattern, true).is_match(text.as_bytes()), "{pattern}");
    }
    assert!(started.elapsed().as_secs() < 30, "took {:?}", started.elapsed());
}
