// Host test of the highlighter (rust/meokit/src/highlight.rs) and of the language files in languages/.
// Run from the repository root by tools/test-input.sh.
extern crate alloc;
#[path = "../sdk/rust/meokit/src/highlight.rs"]
mod highlight;

#[cfg(test)]
mod tests {
    use super::highlight::{matching_bracket, scan_line, Cache, Kind, Language, State};

    fn language(name: &str) -> Language {
        let path = format!("languages/lang-{name}/language.conf");
        Language::parse(&std::fs::read(&path).expect(&path)).unwrap_or_else(|| panic!("{path} is refused"))
    }

    /// Every colored piece of `text` as "kind:piece".
    fn colors(l: &Language, text: &str) -> Vec<String> {
        let mut state = State::default();
        let mut out = Vec::new();
        for line in text.split('\n') {
            state = scan_line(l, state, line, |a, b, kind| {
                let k = match kind {
                    Kind::Comment => "c",
                    Kind::String => "s",
                    Kind::Keyword => "k",
                    Kind::Type => "t",
                    Kind::Constant => "v",
                    Kind::Number => "n",
                    Kind::Function => "f",
                };
                out.push(format!("{k}:{}", &line[a..b]));
            });
        }
        out
    }

    #[test]
    fn every_language_file_loads_and_colors_its_sample() {
        let samples: &[(&str, &str, &[&str])] = &[
            ("c", "#include <a.h>\nint f(void) { return 0x1F; } // é", &["k:#include", "t:int", "f:f", "t:void", "k:return", "n:0x1F", "c:// é"]),
            ("cpp", "class A { auto x = nullptr; };", &["k:class", "k:auto", "v:nullptr"]),
            ("rust", "fn main() { let s = r#\"a \"b\" c\"#; }", &["k:fn", "f:main", "k:let", "s:r#\"a \"b\" c\"#"]),
            ("python", "def f():\n    \"\"\"doc\n    more\"\"\"\n    return None", &["k:def", "f:f", "s:\"\"\"doc", "s:    more\"\"\"", "k:return", "v:None"]),
            ("javascript", "const $a = `x\n` + 1", &["k:const", "s:`x", "s:`", "n:1"]),
            ("typescript", "let n: number = 2", &["k:let", "t:number", "n:2"]),
            ("json", "{\"a\": [1, true]}", &["s:\"a\"", "n:1", "v:true"]),
            ("toml", "a-b.c = \"x\" # y", &["f:a-b.c", "s:\"x\"", "c:# y"]),
            ("yaml", "- on: 'it''s' # c", &["f:on", "s:'it''s'", "c:# c"]),
            ("shell", "if true; then echo 'a'; fi", &["k:if", "k:then", "s:'a'", "k:fi"]),
            ("make", "CC := cc\nifeq ($(A),1)\n# c\nendif", &["f:CC", "k:ifeq", "c:# c", "k:endif"]),
            ("css", "@media screen { a { margin: auto; } } /* c */", &["k:@media", "v:auto", "c:/* c */"]),
            ("html", "<p class=\"a\">it's</p> <!-- c -->", &["k:p", "s:=\"a\"", "c:<!-- c -->"]),
            ("sql", "SELECT 'it''s' from t -- c", &["k:SELECT", "s:'it''s'", "k:from", "c:-- c"]),
            ("go", "func f() string { return `a` }", &["k:func", "f:f", "t:string", "k:return", "s:`a`"]),
        ];
        let folders = std::fs::read_dir("languages").expect("languages/").count();
        assert_eq!(folders, samples.len(), "a sample for every language");
        for (name, text, want) in samples {
            let l = language(name);
            let got = colors(&l, text);
            for piece in *want {
                assert!(got.iter().any(|g| g == piece), "{name}: {piece} not in {got:?}");
            }
        }
    }

    #[test]
    fn capitalised_names_are_types_and_macro_calls_are_marked() {
        let rust = language("rust");
        let got = colors(&rust, "let w: Window = Window::new(format!(MAX, x != (1)));");
        for piece in ["t:Window", "f:new", "f:format!"] {
            assert!(got.iter().any(|g| g == piece), "{piece} not in {got:?}");
        }
        // no small letter: not a type; `!=` calls no macro
        assert!(!got.iter().any(|g| g.ends_with(":MAX") || g.ends_with(":x") || g.ends_with(":x!")), "{got:?}");
    }

    #[test]
    fn comments_nest_where_the_language_says_so_and_strings_end_with_their_line() {
        let rust = language("rust");
        assert_eq!(colors(&rust, "/* a /* b */ c */ fn"), ["c:/* a /* b */ c */", "k:fn"]);
        let c = language("c");
        assert_eq!(colors(&c, "/* a /* b */ int"), ["c:/* a /* b */", "t:int"]);
        assert_eq!(colors(&c, "\"open\nint"), ["s:\"open", "t:int"]);
        assert_eq!(colors(&c, "\"goes \\\non\" int"), ["s:\"goes \\", "s:on\"", "t:int"]);
        assert_eq!(colors(&c, "\"a\\\"é\" x"), ["s:\"a\\\"é\""]);
    }

    #[test]
    fn a_character_literal_opens_only_when_it_closes() {
        let rust = language("rust");
        assert_eq!(colors(&rust, "'\"' fn"), ["s:'\"'", "k:fn"]);
        assert_eq!(colors(&rust, "b'\"' fn"), ["s:'\"'", "k:fn"]);
        assert_eq!(colors(&rust, "fn f<'a>(x: &'a str)"), ["k:fn", "t:str"]);
        for one in ["'é'", "'\\n'", "'\\''", "'\\x41'", "'\\u{1F600}'"] {
            assert_eq!(colors(&rust, one), [format!("s:{one}")]);
        }
        assert_eq!(colors(&rust, "'' fn 'ab' fn"), ["k:fn", "k:fn"]);
    }

    #[test]
    fn spaced_comments_line_keys_tags_and_quotes_in_a_regex() {
        let shell = language("shell");
        assert_eq!(colors(&shell, "a=$# ${x#y} # c"), ["c:# c"]);
        let yaml = language("yaml");
        assert_eq!(colors(&yaml, "  url: a#b"), ["f:url"]);
        assert_eq!(colors(&yaml, "plain text"), Vec::<String>::new());
        let html = language("html");
        assert_eq!(colors(&html, "a p body </div>"), ["k:div"]);
        // JavaScript's regex literals are not known: a quote in one colors its own line at most
        let js = language("javascript");
        assert_eq!(colors(&js, "x = /'/\nlet"), ["s:'/", "k:let"]);
    }

    #[test]
    fn damaged_and_greedy_files_are_refused_without_harm() {
        let good = "format = 1\nname = X\n";
        assert!(Language::parse(good.as_bytes()).is_some());
        assert!(Language::parse(b"format = 1\nname = X\nfuture-key = anything").is_some(), "an unknown key is skipped");
        let long = "a".repeat(64);
        for bad in [
            "name = X\nformat = 1\n",
            "format = 2\nname = X\n",
            "format = 1\n",
            "format = 1\nname = X\nno equals sign\n",
            "format = 1\nname = X\nindent = spaces 99\n",
            "format = 1\nname = X\nblock-comment = /*\n",
            "format = 1\nname = X\nstring = \" \" escape=ab\n",
            "format = 1\nname = X\nbrackets = ((\n",
            &format!("format = 1\nname = X\nkeyword = {long}\n"),
            &format!("format = 1\nname = X\n{}", "keyword = a b c d e f g h\n".repeat(200)),
            &format!("{good}; {}", "x".repeat(33_000)),
        ] {
            assert!(Language::parse(bad.as_bytes()).is_none(), "{bad:.60}");
        }
        assert!(Language::parse(b"format = 1\nname = X\n\xff").is_none());
        // every cut of a real file, and every byte of it changed, ends in a language or in none
        let real = std::fs::read("languages/lang-rust/language.conf").unwrap();
        for i in 0..real.len() {
            let _ = Language::parse(&real[..i]);
            let mut bent = real.clone();
            bent[i] = bent[i].wrapping_add(13);
            if let Some(l) = Language::parse(&bent) {
                colors(&l, "fn a() { r#\"x\"# /* é */ \"é\\\"\" }\n\"");
            }
        }
    }

    fn lines(text: &str) -> Vec<&str> {
        text.split('\n').collect()
    }

    fn states(l: &Language, text: &[&str]) -> Vec<State> {
        let mut c = Cache::default();
        assert!(c.advance(l, text.len(), text.len(), usize::MAX, |i| text[i]));
        (0..text.len()).map(|i| c.state(i)).collect()
    }

    #[test]
    fn states_after_an_edit_are_those_of_a_fresh_scan() {
        let l = language("c");
        let before = "a\n/*\nb\n*/\nc\nd\ne";
        let mut cache = Cache::default();
        let old = lines(before);
        assert!(cache.advance(&l, old.len(), 100, usize::MAX, |i| old[i]));
        for (after, first, last) in [
            ("a\n\nb\n*/\nc\nd\ne", 1, 1),       // the comment is gone
            ("a\n/*\nb\n\nc\nd\ne", 3, 3),       // it does not end
            ("a\n/*\nnew\nnew\nb\n*/\nc\nd\ne", 2, 3), // lines added
            ("a\n/*\nc\nd\ne", 2, 2),            // lines taken
            ("/* x\na\n/*\nb\n*/\nc\nd\ne", 0, 0),
        ] {
            let mut c = Cache::default();
            assert!(c.advance(&l, old.len(), 100, usize::MAX, |i| old[i]));
            let new = lines(after);
            c.edit(first, last, new.len());
            assert!(c.advance(&l, new.len(), 100, usize::MAX, |i| new[i]));
            assert_eq!((0..new.len()).map(|i| c.state(i)).collect::<Vec<_>>(), states(&l, &new), "{after:?}");
        }
    }

    #[test]
    fn several_edits_before_the_states_catch_up() {
        let l = language("c");
        let mut text: Vec<String> = (0..400).map(|i| if i % 50 == 10 { "/*".into() } else if i % 50 == 20 { "*/".into() } else { "x".into() }).collect();
        let mut c = Cache::default();
        let mut seed = 7usize;
        for round in 0..2000 {
            seed = seed.wrapping_mul(1103515245).wrapping_add(12345);
            let at = (seed >> 8) % text.len();
            let changed = match seed % 3 {
                0 => {
                    text[at] = ["x", "/*", "*/"][(seed >> 4) % 3].into();
                    (at, at)
                }
                1 => {
                    text.insert(at, ["y", "/*", "*/"][(seed >> 4) % 3].into());
                    (at, at)
                }
                _ if text.len() > 2 && at + 1 < text.len() => {
                    text.remove(at);
                    (at, at)
                }
                _ => continue,
            };
            c.edit(changed.0, changed.1, text.len());
            // sometimes a little, sometimes not at all
            let budget = if round % 7 == 0 { 2000 } else { 0 };
            c.advance(&l, text.len(), (seed >> 3) % text.len(), budget, |i| &text[i]);
        }
        assert!(c.advance(&l, text.len(), text.len(), usize::MAX, |i| &text[i]));
        let now: Vec<&str> = text.iter().map(String::as_str).collect();
        assert_eq!((0..text.len()).map(|i| c.state(i)).collect::<Vec<_>>(), states(&l, &now));
    }

    #[test]
    fn brackets_match_past_strings_and_comments() {
        let l = language("c");
        let text = lines("f(a, \")\", // )\n  b) { }");
        let mut c = Cache::default();
        c.advance(&l, 2, 1, usize::MAX, |i| text[i]);
        let at = |line, col| matching_bracket(&l, &c, 2, line, col, |i| text[i]);
        assert_eq!(at(0, 2), Some(((0, 1), (1, 3))));
        assert_eq!(at(1, 4), Some(((1, 3), (0, 1))));
        assert_eq!(at(1, 5), Some(((1, 5), (1, 7))));
        assert_eq!(at(0, 6), None, "a bracket in a string");
    }

    /// Timings for the report: `tools/test-input.sh` does not run it (`--ignored --nocapture` does).
    #[test]
    #[ignore]
    fn timings_of_a_large_c_file() {
        let l = language("c");
        let unit = "static int sum(const int *v, int n) // adds\n{\n    int s = 0; // here\n    for (int i = 0; i < n; i++) s += v[i];\n    return s + 0x10 + strlen(\"text\");\n}\n";
        let mut text = unit.repeat((16 << 20) / unit.len());
        let split = |t: &str| -> Vec<(usize, usize)> {
            let mut v = Vec::new();
            let mut a = 0;
            for line in t.split('\n') {
                v.push((a, a + line.len()));
                a += line.len() + 1;
            }
            v
        };
        let rows = split(&text);
        let mut c = Cache::default();
        let t0 = std::time::Instant::now();
        c.advance(&l, rows.len(), 40, usize::MAX, |i| &text[rows[i].0..rows[i].1]);
        for i in 0..40 {
            scan_line(&l, c.state(i), &text[rows[i].0..rows[i].1], |_, _, _| {});
        }
        let first = t0.elapsed();
        c.advance(&l, rows.len(), rows.len(), usize::MAX, |i| &text[rows[i].0..rows[i].1]);
        let full = t0.elapsed();
        text.insert_str(0, "/*");
        let rows = split(&text);
        let t1 = std::time::Instant::now();
        c.edit(0, 0, rows.len());
        c.advance(&l, rows.len(), 40, usize::MAX, |i| &text[rows[i].0..rows[i].1]);
        let key = t1.elapsed();
        c.advance(&l, rows.len(), rows.len(), usize::MAX, |i| &text[rows[i].0..rows[i].1]);
        // a line of 1 MB after 64 KB of ordinary lines: a key in it
        let mut long = unit.repeat((64 << 10) / unit.len());
        let at = long.len();
        long.push_str(&"\"a\" /*b*/ ".repeat((1 << 20) / 10));
        long.push('\n');
        long.push_str(unit);
        let rows_l = split(&long);
        let mut d = Cache::default();
        d.advance(&l, rows_l.len(), rows_l.len(), usize::MAX, |i| &long[rows_l[i].0..rows_l[i].1]);
        let row = rows_l.iter().position(|r| r.0 == at).unwrap();
        long.insert(at + 100, 'x');
        let rows_l = split(&long);
        let t2 = std::time::Instant::now();
        d.edit(row, row, rows_l.len());
        d.advance(&l, rows_l.len(), rows_l.len(), usize::MAX, |i| &long[rows_l[i].0..rows_l[i].1]);
        println!("a key in a 1 MB line: {:?}", t2.elapsed());
        println!("{} lines: first screen {first:?}, full pass {full:?}, key at the start {key:?}, its full pass {:?}", rows.len(), t1.elapsed());
    }
}
