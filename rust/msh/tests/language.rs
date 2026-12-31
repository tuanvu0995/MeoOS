//! Host tests for the shell language and editor.
use msh::{
    editor::{Editor, Key},
    Output, Stage, Sys,
};
use std::collections::BTreeMap;

#[derive(Default)]
struct Host {
    cwd: String,
    out: String,
    errors: String,
    calls: Vec<(Vec<Stage>, BTreeMap<String, String>)>,
    files: BTreeMap<String, String>,
}

impl Sys for Host {
    fn cwd(&mut self) -> String {
        self.cwd.clone()
    }
    fn chdir(&mut self, path: &str) -> bool {
        self.cwd = path.into();
        true
    }
    fn entries(&mut self, path: &str) -> Vec<(String, bool)> {
        if path == "/home/test" {
            return vec![("a.txt".into(), false)];
        }
        if path == "." {
            vec![
                ("one".into(), true),
                ("one.txt".into(), false),
                ("two.txt".into(), false),
                (".hidden".into(), false),
            ]
        } else {
            Vec::new()
        }
    }
    fn exists(&mut self, path: &str) -> bool {
        self.files.contains_key(path) || matches!(path, "/home" | "/home/test" | "/home/test/a.txt" | "one" | "one/x.c")
    }
    fn file_test(&mut self, path: &str, _: bool) -> Option<(bool, bool, bool, u64)> {
        match path {
            "/etc/hostname" => Some((true, false, false, 4)),
            "/etc" => Some((false, true, false, 0)),
            _ => self.files.get(path).map(|s| (true, false, false, s.len() as u64)),
        }
    }
    fn executable(&mut self, _: &str) -> bool {
        false
    }
    fn pipeline(&mut self, stages: &[Stage], env: &BTreeMap<String, String>, _: bool) -> Output {
        self.calls.push((stages.to_vec(), env.clone()));
        let status = if stages[0].args[0] == "fail" { 7 } else { 0 };
        Output {
            status,
            stdout: if stages[0].args[0] == "say" {
                "answer\n\n".into()
            } else {
                String::new()
            },
        }
    }
    fn write_file(&mut self, path: &str, text: &str, append: bool) -> bool {
        let file = self.files.entry(path.into()).or_default();
        if !append {
            file.clear();
        }
        file.push_str(text);
        true
    }
    fn write(&mut self, text: &str) {
        self.out.push_str(text);
    }
    fn error(&mut self, text: &str) {
        self.errors.push_str(text);
    }
}

#[test]
fn quoting_expansion_and_globs() {
    let mut host = Host::default();
    let mut shell = msh::Shell::new(BTreeMap::from([("HOME".into(), "/home/test".into())]));
    assert_eq!(
        shell.run(&mut host, r#"X='a b'; tool "$X" '$X' ~/*.txt *.txt "*.txt" $MISSING"#),
        0
    );
    let args = &host.calls[0].0[0].args;
    assert_eq!(
        args,
        &["tool", "a b", "$X", "/home/test/a.txt", "one.txt", "two.txt", "*.txt"]
    );
}

#[test]
fn operators_status_and_substitution() {
    let mut host = Host::default();
    let mut shell = msh::Shell::new(BTreeMap::new());
    assert_eq!(shell.run(&mut host, "fail && skipped || tool $?; echo \"$(say)\""), 0);
    assert_eq!(host.calls.len(), 3);
    assert_eq!(host.calls[1].0[0].args, ["tool", "7"]);
    assert_eq!(host.out, "answer\n");
}

#[test]
fn pipeline_redirects_and_exports() {
    let mut host = Host::default();
    let mut shell = msh::Shell::new(BTreeMap::new());
    shell.run(&mut host, "export PATH=/tools X='two words'; a < in | b > out 2>&1");
    let (stages, env) = &host.calls[0];
    assert_eq!(env.get("X").map(String::as_str), Some("two words"));
    assert_eq!(stages.len(), 2);
    assert_eq!(stages[0].redirects[0].target, "in");
    assert_eq!(stages[1].redirects[1].kind, msh::RedirectKind::ErrorToOutput);
    shell.run(&mut host, "unset X; echo hello > file; echo again >> file");
    assert_eq!(host.files["file"], "hello\nagain\n");
}

#[test]
fn syntax_errors_do_not_run_anything() {
    let mut host = Host::default();
    let mut shell = msh::Shell::new(BTreeMap::new());
    for line in ["tool; echo '", "tool |", "tool &&", "tool >"] {
        assert_eq!(shell.run(&mut host, line), 2);
    }
    assert!(host.calls.is_empty());
}

#[test]
fn unicode_editing_and_history() {
    let mut editor = Editor::new(vec!["echo previous".into()]);
    for c in "a\u{301}ế".chars() {
        editor.key(Key::Char(c));
    }
    editor.key(Key::Backspace);
    assert_eq!(editor.line, "a\u{301}");
    editor.key(Key::Backspace);
    assert!(editor.line.is_empty());
    editor.key(Key::Up);
    assert_eq!(editor.line, "echo previous");
    editor.accept();
    for c in "echo p".chars() {
        editor.key(Key::Char(c));
    }
    assert_eq!(editor.suggestion(), "revious");
    editor.key(Key::Right);
    assert_eq!(editor.line, "echo previous");
}

#[test]
fn builtin_streams_follow_redirection_order() {
    let mut host = Host::default();
    let mut shell = msh::Shell::new(BTreeMap::new());
    shell.run(&mut host, "echo hello > first > second; export 1BAD=x 2> errors");
    assert_eq!(host.files["first"], "");
    assert_eq!(host.files["second"], "hello\n");
    assert!(host.files["errors"].contains("invalid"));
    assert!(host.errors.is_empty());
    shell.run(&mut host, "export 1BAD=x 2>&1 > output");
    assert!(host.out.contains("invalid"));
    assert_eq!(host.files["output"], "");
}

#[test]
fn substitution_isolated_and_status_preserved() {
    let mut host = Host {
        cwd: "/home".into(),
        ..Host::default()
    };
    let mut shell = msh::Shell::new(BTreeMap::new());
    shell.run(&mut host, "X=old; Y=$(cd /tmp); Z=$(exit); W=$(X=new)");
    assert_eq!(host.cwd, "/home");
    assert_eq!(shell.variable("X"), "old");
    assert!(!shell.exiting);
    assert_eq!(shell.run(&mut host, "X=$(false)"), 1);
    assert_eq!(shell.run(&mut host, "tool; echo $(echo |)"), 2);
    assert!(host.calls.is_empty());
    assert_eq!(shell.run(&mut host, "echo $((1+1))"), 2);
}

#[test]
fn assignments_arguments_and_operators() {
    let mut host = Host::default();
    let mut shell = msh::Shell::new(BTreeMap::from([("HOME".into(), "/home/test".into())]));
    shell.set_arguments(&["one".into(), "two words".into()]);
    shell.run(
        &mut host,
        "A=1 B=~; C=3 tool; tool \"$@\" $# $1; echo -ne 'a\\nb' 1> out; echo err >&2",
    );
    assert_eq!(shell.variable("A"), "1");
    assert_eq!(shell.variable("B"), "/home/test");
    assert_eq!(shell.variable("C"), "");
    assert_eq!(host.calls[0].1.get("C").map(String::as_str), Some("3"));
    assert_eq!(host.calls[1].0[0].args, ["tool", "one", "two words", "2", "one"]);
    assert_eq!(host.files["out"], "a\nb");
    assert_eq!(host.errors, "err\n");
    shell.run(&mut host, "true &&\n echo yes; false ||\n echo no; echo a\\\nb");
    assert!(host.out.ends_with("yes\nno\nab\n"));
}

#[test]
fn builtin_tests_and_echo() {
    let mut host = Host::default();
    let mut shell = msh::Shell::new(BTreeMap::new());
    shell.run(&mut host, "echo -n hello; test 2 -gt 1; [ x = x ]; false || true");
    assert_eq!(host.out, "hello");
    assert_eq!(shell.run(&mut host, "false"), 1);
}

#[test]
fn completion_after_redirection() {
    let mut host = Host::default();
    let shell = msh::Shell::new(BTreeMap::new());
    assert!(shell.completions(&mut host, "echo >on", 8).contains(&"one.txt".into()));
    let mut editor = Editor::new(Vec::new());
    for c in "echo >on".chars() {
        editor.key(Key::Char(c));
    }
    editor.complete(&["one.txt".into()]);
    assert_eq!(editor.line, "echo >one.txt ");
}

#[test]
fn absolute_and_multicomponent_globs() {
    let mut host = Host::default();
    let mut shell = msh::Shell::new(BTreeMap::from([("HOME".into(), "/home/test".into())]));
    shell.run(&mut host, r#"D=/home/test; tool "$HOME"/*.txt $D/*.txt */x.c"#);
    assert_eq!(
        host.calls[0].0[0].args,
        ["tool", "/home/test/a.txt", "/home/test/a.txt", "one/x.c"]
    );
}

#[test]
fn history_in_pipeline_uses_current_history() {
    let mut host = Host::default();
    let mut shell = msh::Shell::new(BTreeMap::new());
    shell.set_history(&["echo previous".into()]);
    shell.run(&mut host, "history | filter");
    assert_eq!(host.calls[0].0[0].args, ["history"]);
    assert_eq!(host.calls[0].0.len(), 2);
}

#[test]
fn test_file_operators_and_errors() {
    let mut h = Host::default();
    let mut s = msh::Shell::new(BTreeMap::new());
    assert_eq!(
        s.run(&mut h, "[ -f /etc/hostname ] && [ -d /etc ] && test ! -s /etc"),
        0
    );
    assert_eq!(s.run(&mut h, "test -e /missing"), 1);
    assert_eq!(s.run(&mut h, "test -bad x"), 2);
    assert_eq!(s.run(&mut h, "test x -eq 1"), 2);
    assert_eq!(s.run(&mut h, "[ x"), 2);
    assert!(h.errors.contains("unknown operator") && h.errors.contains("integer expression expected"));
}

#[test]
fn assignments_are_literal_and_scoped() {
    let mut h = Host {
        cwd: "/home".into(),
        ..Host::default()
    };
    let mut s = msh::Shell::new(BTreeMap::new());
    s.run(&mut h, "X=*.txt; A=1 first | second; V=a=b; \"A=1\"; $V");
    assert_eq!(s.variable("X"), "*.txt");
    assert_eq!(h.calls[0].0[0].env.get("A").map(String::as_str), Some("1"));
    assert!(!h.calls[0].0[1].env.contains_key("A"));
    assert_eq!(h.calls[1].0[0].args, ["A=1"]);
    assert_eq!(h.calls[2].0[0].args, ["a=b"]);
    s.run(&mut h, "A=1 cd /tmp");
    assert_eq!(s.variable("PWD"), "/tmp");
    assert_eq!(s.variable("A"), "");
}

#[test]
fn suggestions_history_and_terminal_edge() {
    let mut e = Editor::new((0..300).map(|i| format!("echo {i}")).collect());
    assert_eq!(e.history().len(), 200);
    for c in "echo ".chars() {
        e.key(Key::Char(c));
    }
    e.set_suggestions(false);
    e.key(Key::Right);
    e.key(Key::End);
    e.key(Key::WordRight);
    assert_eq!(e.line, "echo ");
    assert_eq!(msh::position("12345", 5, |_| 1), (0, 4));
    assert_eq!(msh::position("123456", 5, |_| 1), (1, 1));
    let mut huge = vec!["x".repeat(9000), "last".into()];
    msh::editor::bound_history(&mut huge);
    assert_eq!(huge, ["last"]);
}

#[test]
fn positional_braces_and_star() {
    let mut h = Host::default();
    let mut s = msh::Shell::new(BTreeMap::new());
    s.set_arguments(&["one".into(), "two".into()]);
    s.run(&mut h, "tool ${1} \"$*\"");
    assert_eq!(h.calls[0].0[0].args, ["tool", "one", "one two"]);
}
