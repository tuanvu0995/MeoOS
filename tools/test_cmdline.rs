// Host test wrapper for the command lines of sys::launch (run by tools/test-input.sh).
extern crate alloc;
#[path = "../sdk/rust/meokit/src/cmdline.rs"]
mod cmdline;
use cmdline::{build, quote_arg, words, LineError, LINE_MAX};

/// What the shell's interpreter makes of a line: its words, or None where it would see more than one
/// simple command (an operator outside quotes, an expansion, an open quote). A model of scan_word and
/// expand_word in shell/sh_interp.c for the cases a quoted line can produce.
fn shell_words(line: &str) -> Option<Vec<String>> {
    let b: Vec<char> = line.chars().collect();
    let (mut words, mut cur, mut started, mut i) = (Vec::new(), String::new(), false, 0);
    while i < b.len() {
        match b[i] {
            ' ' | '\t' => {
                if started {
                    words.push(core::mem::take(&mut cur));
                    started = false;
                }
                i += 1;
            }
            '\'' => {
                started = true;
                i += 1;
                while i < b.len() && b[i] != '\'' {
                    cur.push(b[i]);
                    i += 1;
                }
                if i == b.len() {
                    return None; // open quote
                }
                i += 1;
            }
            '\\' => {
                if i + 1 == b.len() {
                    return None;
                }
                cur.push(b[i + 1]);
                started = true;
                i += 2;
            }
            ';' | '&' | '|' | '<' | '>' | '$' | '`' | '"' | '\n' | '#' | '(' | ')' | '{' | '}' => return None,
            '*' | '?' | '[' | ']' | '~' | '!' => return None,
            c => {
                cur.push(c);
                started = true;
                i += 1;
            }
        }
    }
    if started {
        words.push(cur);
    }
    Some(words)
}

#[test]
fn hostile_names_stay_one_argument() {
    // one name is Vietnamese on purpose: quoting must leave characters beyond ASCII alone
    let names = [
        "plain.txt", "with space.txt", "a;touch /root/MARKER", "a\"b", "it's", "''", "'", "-rf", "--help", "a&b",
        "a|b", "a&&b", "$HOME", "$(reboot)", "`reboot`", "a\\", "\\", "a\nreboot", "tab\there", "\u{1}\u{7f}",
        "a>b", "a<b", "*", "?", "~", "x=y", "#c", "a b;c'd\"e$f`g\\h", "tiếng Việt.txt", "",
    ];
    for n in names {
        let path = format!("/root/{}", n);
        for arg in [n, path.as_str()] {
            let line = build("editor", &[arg]).unwrap();
            assert_eq!(shell_words(&line), Some(vec![String::from("editor"), String::from(arg)]), "line {:?}", line);
        }
    }
}

#[test]
fn several_arguments() {
    let line = build("prog", &["a b", "c'd", ""]).unwrap();
    assert_eq!(shell_words(&line).unwrap(), ["prog", "a b", "c'd", ""]);
    assert_eq!(build("prog", &[]).unwrap(), "prog");
}

#[test]
fn quote_arg_form() {
    assert_eq!(quote_arg("a"), "'a'");
    assert_eq!(quote_arg("it's"), "'it'\\''s'");
    assert_eq!(quote_arg(""), "''");
}

#[test]
fn refusals() {
    for p in ["", "-x", "a b", "a;b", "a/b", "a'b", "$x"] {
        assert_eq!(build(p, &[]), Err(LineError::BadProgram), "{:?}", p);
    }
    assert_eq!(build("p", &["a\0b"]), Err(LineError::Nul));
    let fits = "x".repeat(LINE_MAX - 4); // p + blank + two quotes
    assert!(build("p", &[fits.as_str()]).is_ok());
    let long = "x".repeat(LINE_MAX - 3);
    assert_eq!(build("p", &[long.as_str()]), Err(LineError::TooLong));
    let quotes = "'".repeat(LINE_MAX / 4); // each quote becomes four bytes
    assert_eq!(build("editor", &[quotes.as_str()]), Err(LineError::TooLong));
}

#[test]
fn words_reads_back_what_build_writes() {
    for arg in ["/notes.txt", "a b", "it's", "x;rm -r /", "'", "", "\\n"] {
        assert_eq!(words(&quote_arg(arg)), [arg], "{arg:?}");
    }
    assert_eq!(words("network  now"), ["network", "now"]);
    assert!(words("  ").is_empty());
}
