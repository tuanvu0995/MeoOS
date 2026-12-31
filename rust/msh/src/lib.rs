//! The MeoOS shell. Parsing, expansion and editing are independent of the host system.
#![no_std]

extern crate alloc;

mod display;
pub mod editor;
mod expand;
mod parse;
pub use display::{highlight, position, render};

use alloc::collections::{BTreeMap, BTreeSet};
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
pub use parse::{Redirect, RedirectKind};

/// One expanded command, with redirections in source order.
#[derive(Clone, Debug, PartialEq)]
pub struct Stage {
    pub args: Vec<String>,
    pub redirects: Vec<Redirect>,
    /// Environment for this stage, including its assignment prefixes.
    pub env: BTreeMap<String, String>,
}

/// The result of running a pipeline. Captured output is used by command substitution.
pub struct Output {
    pub status: i32,
    pub stdout: String,
}

/// Operations supplied by the host. Paths are interpreted relative to the current directory.
pub trait Sys {
    fn cwd(&mut self) -> String;
    fn chdir(&mut self, path: &str) -> bool;
    fn entries(&mut self, path: &str) -> Vec<(String, bool)>;
    fn exists(&mut self, path: &str) -> bool;
    /// File properties for the test builtin. Follow links unless requested otherwise.
    fn file_test(&mut self, _path: &str, _follow: bool) -> Option<(bool, bool, bool, u64)> {
        None
    }
    fn executable(&mut self, path: &str) -> bool;
    fn pipeline(&mut self, stages: &[Stage], env: &BTreeMap<String, String>, capture: bool) -> Output;
    fn write_file(&mut self, path: &str, text: &str, append: bool) -> bool;
    fn write(&mut self, text: &str);
    fn error(&mut self, text: &str);
}

#[derive(Clone)]
enum Sink {
    Out,
    Err,
    File(String),
}

/// Shell variables, exported names and the last command status.
pub struct Shell {
    vars: BTreeMap<String, String>,
    exported: BTreeSet<String>,
    history: Vec<String>,
    positional: Vec<String>,
    sub_status: Option<i32>,
    pub status: i32,
    pub exiting: bool,
}

impl Shell {
    /// Start with the environment supplied by the host.
    pub fn new(mut env: BTreeMap<String, String>) -> Self {
        env.entry("PATH".into()).or_insert_with(|| "/system/apps".into());
        let exported = env.keys().cloned().collect();
        Self {
            vars: env,
            exported,
            history: Vec::new(),
            positional: Vec::new(),
            sub_status: None,
            status: 0,
            exiting: false,
        }
    }

    /// Set the interactive history used by the history builtin.
    pub fn set_history(&mut self, history: &[String]) {
        self.history = history.to_vec();
        editor::bound_history(&mut self.history);
    }

    /// Set the arguments of a script, excluding its file name.
    pub fn set_arguments(&mut self, args: &[String]) {
        self.positional = args.to_vec();
    }

    /// Return a variable without expanding it.
    pub fn variable(&self, name: &str) -> &str {
        self.vars.get(name).map_or("", String::as_str)
    }

    /// Parse the whole input before executing any command.
    pub fn run(&mut self, sys: &mut dyn Sys, source: &str) -> i32 {
        let tree = match parse::parse(source) {
            Ok(tree) => tree,
            Err(e) => {
                sys.error(&format!("msh: {e}\n"));
                self.status = 2;
                return 2;
            }
        };
        self.execute(sys, &tree, false).status
    }

    fn execute(&mut self, sys: &mut dyn Sys, tree: &[parse::Item], capture: bool) -> Output {
        let mut stdout = String::new();
        for item in tree {
            if self.exiting {
                break;
            }
            if (item.when == parse::When::Success && self.status != 0)
                || (item.when == parse::When::Failure && self.status == 0)
            {
                continue;
            }
            let mut stages = Vec::new();
            let mut restore = Vec::new();
            self.sub_status = None;
            for command in &item.commands {
                let mut args = Vec::new();
                let mut words = command.words.iter().peekable();
                let mut assignments = Vec::new();
                while let Some(word) = words.peek() {
                    let Some((key, value)) = word.split_once('=') else {
                        break;
                    };
                    if !expand::identifier(key) {
                        break;
                    }
                    assignments.push((key.to_string(), value.to_string()));
                    words.next();
                }
                let only_assignments = words.peek().is_none();
                let scoped = item.commands.len() > 1 || !only_assignments;
                let mut previous = Vec::new();
                for (key, value) in assignments {
                    if matches!(key.as_str(), "USER" | "HOME" | "C3_APPDATA" | "XDG_CACHE_HOME") {
                        sys.error("msh: assignment to system variable denied\n");
                        self.status = 1;
                        return Output { status: 1, stdout };
                    }
                    if scoped {
                        previous.push((key.clone(), self.vars.get(&key).cloned(), self.exported.contains(&key)));
                    }
                    let value = self.expand_value(sys, &value);
                    self.vars.insert(key.clone(), value);
                    if !only_assignments {
                        self.exported.insert(key);
                    }
                }
                for word in words {
                    args.extend(self.expand_word(sys, word));
                }
                let mut redirects = Vec::new();
                for (kind, word) in &command.redirects {
                    let target = if let Some(word) = word {
                        let values = self.expand_word(sys, word);
                        if values.len() != 1 {
                            sys.error("msh: ambiguous redirection\n");
                            self.status = 1;
                            return Output {
                                status: self.status,
                                stdout,
                            };
                        }
                        values[0].clone()
                    } else {
                        String::new()
                    };
                    redirects.push(Redirect { kind: *kind, target });
                }
                let env = self.environment();
                if item.commands.len() > 1 {
                    self.restore_prefixes(previous);
                    if args.is_empty() {
                        args.push("true".into());
                    }
                } else {
                    restore = previous;
                }
                stages.push(Stage { args, redirects, env });
            }
            let output = if stages.len() == 1 {
                let mut errors = String::new();
                if stages[0].args.is_empty() {
                    Output {
                        status: self.sub_status.unwrap_or(0),
                        stdout: String::new(),
                    }
                } else if let Some(mut result) = self.builtin(sys, &stages[0].args, &mut errors) {
                    let mut out = Sink::Out;
                    let mut err = Sink::Err;
                    let mut valid = true;
                    for redir in &stages[0].redirects {
                        use RedirectKind::*;
                        match redir.kind {
                            Input => {
                                if !sys.exists(&redir.target) {
                                    valid = false;
                                }
                            }
                            ErrorToOutput => err = out.clone(),
                            OutputToError => out = err.clone(),
                            Output | Append | Error | ErrorAppend => {
                                let append = matches!(redir.kind, Append | ErrorAppend);
                                if !sys.write_file(&redir.target, "", append) {
                                    valid = false;
                                }
                                let sink = Sink::File(redir.target.clone());
                                if matches!(redir.kind, Output | Append) {
                                    out = sink;
                                } else {
                                    err = sink;
                                }
                            }
                        }
                    }
                    if !valid {
                        sys.error("msh: redirection failed\n");
                        result.status = 1;
                        result.stdout.clear();
                    } else {
                        let mut captured = String::new();
                        for (sink, text) in [(out, result.stdout.as_str()), (err, errors.as_str())] {
                            match sink {
                                Sink::Out if capture => captured.push_str(text),
                                Sink::Out => sys.write(text),
                                Sink::Err => sys.error(text),
                                Sink::File(path) => {
                                    if !text.is_empty() && !sys.write_file(&path, text, true) {
                                        result.status = 1;
                                    }
                                }
                            }
                        }
                        result.stdout = captured;
                    }
                    result
                } else {
                    sys.pipeline(&stages, &self.environment(), capture)
                }
            } else {
                sys.pipeline(&stages, &self.environment(), capture)
            };
            self.restore_prefixes(restore);
            self.status = output.status;
            stdout.push_str(&output.stdout);
            if self.status == 130 {
                break;
            }
        }
        Output {
            status: self.status,
            stdout,
        }
    }

    fn restore_prefixes(&mut self, previous: Vec<(String, Option<String>, bool)>) {
        for (key, value, exported) in previous.into_iter().rev() {
            if let Some(value) = value {
                self.vars.insert(key.clone(), value);
            } else {
                self.vars.remove(&key);
            }
            if exported {
                self.exported.insert(key);
            } else {
                self.exported.remove(&key);
            }
        }
    }

    fn environment(&self) -> BTreeMap<String, String> {
        self.exported
            .iter()
            .filter_map(|key| self.vars.get(key).map(|v| (key.clone(), v.clone())))
            .collect()
    }

    fn builtin(&mut self, sys: &mut dyn Sys, args: &[String], errors: &mut String) -> Option<Output> {
        let mut text = String::new();
        let mut status = 0;
        let Some(name) = args.first() else {
            return Some(Output { status, stdout: text });
        };
        match name.as_str() {
            "cd" => {
                let path = args.get(1).map_or(self.variable("HOME"), String::as_str).to_owned();
                if args.len() > 2 || path.is_empty() || !sys.chdir(&path) {
                    errors.push_str("msh: cd: cannot change directory\n");
                    status = 1;
                } else {
                    self.vars.insert("PWD".into(), sys.cwd());
                }
            }
            "echo" => {
                let mut i = 1;
                let mut newline = true;
                let mut escapes = false;
                while let Some(opt) = args.get(i) {
                    let Some(flags) = opt.strip_prefix('-') else { break };
                    if flags.is_empty() || !flags.chars().all(|c| matches!(c, 'n' | 'e' | 'E')) {
                        break;
                    }
                    for flag in flags.chars() {
                        match flag {
                            'n' => newline = false,
                            'e' => escapes = true,
                            _ => escapes = false,
                        }
                    }
                    i += 1;
                }
                let value = args[i..].join(" ");
                if escapes {
                    let mut chars = value.chars();
                    while let Some(c) = chars.next() {
                        if c != '\\' {
                            text.push(c);
                            continue;
                        }
                        match chars.next() {
                            Some('n') => text.push('\n'),
                            Some('t') => text.push('\t'),
                            Some('r') => text.push('\r'),
                            Some('\\') => text.push('\\'),
                            Some('c') => {
                                newline = false;
                                break;
                            }
                            Some(c) => {
                                text.push('\\');
                                text.push(c);
                            }
                            None => text.push('\\'),
                        }
                    }
                } else {
                    text.push_str(&value);
                }
                if newline {
                    text.push('\n');
                }
            }
            "true" => {}
            "false" => status = 1,
            "test" | "[" => {
                let mut a = &args[1..];
                if name == "[" {
                    if a.last().is_none_or(|s| s != "]") {
                        errors.push_str("[: missing ]\n");
                        status = 2;
                    } else {
                        a = &a[..a.len() - 1];
                    }
                }
                if status == 0 {
                    status = match test_expression(sys, a) {
                        Ok(true) => 0,
                        Ok(false) => 1,
                        Err(message) => {
                            errors.push_str(&format!("test: {message}\n"));
                            2
                        }
                    };
                }
            }
            "history" => {
                for (i, line) in self.history.iter().enumerate() {
                    text.push_str(&format!("{:>4}  {line}\n", i + 1));
                }
            }
            "pwd" => {
                text.push_str(&sys.cwd());
                text.push('\n');
            }
            "exit" => {
                status = args.get(1).and_then(|s| s.parse::<i32>().ok()).unwrap_or(self.status);
                self.exiting = true;
            }
            "export" => {
                for arg in &args[1..] {
                    let (key, value) = arg.split_once('=').map_or((arg.as_str(), None), |(k, v)| (k, Some(v)));
                    if !expand::identifier(key) || matches!(key, "USER" | "HOME" | "C3_APPDATA" | "XDG_CACHE_HOME") {
                        errors.push_str("msh: export: invalid or system variable\n");
                        status = 1;
                        continue;
                    }
                    if let Some(v) = value {
                        self.vars.insert(key.into(), v.into());
                    } else {
                        self.vars.entry(key.into()).or_default();
                    }
                    self.exported.insert(key.into());
                }
            }
            "unset" => {
                for key in &args[1..] {
                    if matches!(key.as_str(), "USER" | "HOME" | "C3_APPDATA" | "XDG_CACHE_HOME") {
                        status = 1;
                    } else {
                        self.vars.remove(key);
                        self.exported.remove(key);
                    }
                }
            }
            _ => {
                return None;
            }
        }
        Some(Output { status, stdout: text })
    }
}

use alloc::borrow::ToOwned;

fn test_expression(sys: &mut dyn Sys, args: &[String]) -> Result<bool, String> {
    if args.first().is_some_and(|s| s == "!") {
        return test_expression(sys, &args[1..]).map(|v| !v);
    }
    Ok(match args {
        [] => false,
        [s] => !s.is_empty(),
        [op, s] => match op.as_str() {
            "-n" => !s.is_empty(),
            "-z" => s.is_empty(),
            "-e" | "-f" | "-d" | "-s" | "-L" | "-h" => {
                let info = sys.file_test(s, !matches!(op.as_str(), "-L" | "-h"));
                match op.as_str() {
                    "-e" => info.is_some(),
                    "-f" => info.is_some_and(|i| i.0),
                    "-d" => info.is_some_and(|i| i.1),
                    "-s" => info.is_some_and(|i| i.3 > 0),
                    _ => info.is_some_and(|i| i.2),
                }
            }
            _ => return Err(format!("{op}: unknown operator")),
        },
        [a, op, b] => match op.as_str() {
            "=" | "==" => a == b,
            "!=" => a != b,
            "-eq" | "-ne" | "-lt" | "-le" | "-gt" | "-ge" => {
                let (Ok(a), Ok(b)) = (a.parse::<i64>(), b.parse::<i64>()) else {
                    return Err("integer expression expected".into());
                };
                match op.as_str() {
                    "-eq" => a == b,
                    "-ne" => a != b,
                    "-lt" => a < b,
                    "-le" => a <= b,
                    "-gt" => a > b,
                    _ => a >= b,
                }
            }
            _ => return Err(format!("{op}: unknown operator")),
        },
        _ => return Err("too many arguments".into()),
    })
}
