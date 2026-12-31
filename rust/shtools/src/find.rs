//! find. The expression is parsed into a tree once and then asked about every entry; names are walked in byte
//! order.

use crate::pathparts::split_entry;
use crate::{Meta, Run};
use alloc::boxed::Box;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

/// Folder levels followed.
const MAX_DEPTH: usize = 32;
/// Deepest nesting of ( ) and !.
const MAX_NESTING: usize = 32;
/// Names collected for one `-exec ... +`.
const BATCH: usize = 200;

enum Expr {
    True,
    Name { pattern: Vec<char>, path: bool, ignore_case: bool },
    Type(char),
    /// -1 less than, 0 exactly, 1 more than; the number; the bytes of one unit.
    Size(i8, u64, u64),
    Empty,
    Print(u8),
    Delete,
    Prune,
    Exec { command: Vec<String>, batch: bool, id: usize },
    Not(Box<Expr>),
    And(Box<Expr>, Box<Expr>),
    Or(Box<Expr>, Box<Expr>),
}

/// `*`, `?` and `[...]` against a whole name.
pub(crate) fn glob(pattern: &[char], name: &[char]) -> bool {
    let (mut p, mut n) = (0, 0);
    let mut star: Option<(usize, usize)> = None;
    while n < name.len() {
        let step = match pattern.get(p) {
            Some('*') => {
                star = Some((p + 1, n));
                p += 1;
                continue;
            }
            Some('?') => Some(p + 1),
            Some('[') => set(pattern, p, name[n]),
            Some('\\') if p + 1 < pattern.len() => (pattern[p + 1] == name[n]).then_some(p + 2),
            Some(&c) => (c == name[n]).then_some(p + 1),
            None => None,
        };
        match step {
            Some(next) => (p, n) = (next, n + 1),
            None => {
                let Some((after, at)) = star else { return false };
                star = Some((after, at + 1));
                (p, n) = (after, at + 1);
            }
        }
    }
    pattern[p..].iter().all(|&c| c == '*')
}

/// The set that starts at pattern[p]: where it ends, if `c` is in it.
fn set(pattern: &[char], p: usize, c: char) -> Option<usize> {
    let mut i = p + 1;
    let negated = matches!(pattern.get(i), Some('!' | '^'));
    i += usize::from(negated);
    let (mut inside, mut first) = (false, true);
    while let Some(&low) = pattern.get(i) {
        if low == ']' && !first {
            return (inside != negated).then_some(i + 1);
        }
        first = false;
        if pattern.get(i + 1) == Some(&'-') && pattern.get(i + 2).is_some_and(|&h| h != ']') {
            inside |= low <= c && c <= pattern[i + 2];
            i += 3;
        } else {
            inside |= low == c;
            i += 1;
        }
    }
    (c == '[').then_some(p + 1) // no closing bracket: an ordinary '['
}

struct Parser<'a> {
    words: &'a [String],
    at: usize,
    depth: usize,
    max_depth: usize,
    min_depth: usize,
    acts: bool,
    execs: usize,
}

impl Parser<'_> {
    fn next(&mut self, of: &str) -> Result<String, String> {
        let word = self.words.get(self.at).cloned().ok_or_else(|| format!("{of} needs an argument"))?;
        self.at += 1;
        Ok(word)
    }

    fn peek(&self) -> Option<&str> {
        self.words.get(self.at).map(String::as_str)
    }

    fn or(&mut self) -> Result<Expr, String> {
        let mut left = self.and()?;
        while matches!(self.peek(), Some("-o" | "-or")) {
            self.at += 1;
            left = Expr::Or(Box::new(left), Box::new(self.and()?));
        }
        Ok(left)
    }

    fn and(&mut self) -> Result<Expr, String> {
        let mut left = self.not()?;
        loop {
            match self.peek() {
                None | Some("-o" | "-or" | ")") => return Ok(left),
                Some("-a" | "-and") => self.at += 1,
                _ => {}
            }
            left = Expr::And(Box::new(left), Box::new(self.not()?));
        }
    }

    fn not(&mut self) -> Result<Expr, String> {
        self.depth += 1;
        if self.depth > MAX_NESTING || self.words.len() > 200 {
            return Err("expression too long".into());
        }
        let out = if matches!(self.peek(), Some("!" | "-not")) {
            self.at += 1;
            Expr::Not(Box::new(self.not()?))
        } else {
            self.primary()?
        };
        self.depth -= 1;
        Ok(out)
    }

    fn primary(&mut self) -> Result<Expr, String> {
        let word = self.next("the expression")?;
        let number = |text: &str| text.parse::<usize>().map_err(|_| format!("invalid number '{text}'"));
        Ok(match word.as_str() {
            "(" => {
                let inside = self.or()?;
                if self.next("(")? != ")" {
                    return Err("missing )".into());
                }
                inside
            }
            "-name" | "-iname" | "-path" | "-ipath" => {
                let ignore_case = word.starts_with("-i");
                let text = self.next(&word)?;
                let text = if ignore_case { text.to_lowercase() } else { text };
                Expr::Name { pattern: text.chars().collect(), path: word.ends_with("path"), ignore_case }
            }
            "-type" => match self.next(&word)?.as_str() {
                t @ ("f" | "d" | "l") => Expr::Type(t.chars().next().unwrap_or('f')),
                other => return Err(format!("unknown type '{other}'")),
            },
            "-size" => {
                let text = self.next(&word)?;
                let (sign, rest) = match text.as_bytes().first() {
                    Some(b'+') => (1, &text[1..]),
                    Some(b'-') => (-1, &text[1..]),
                    _ => (0, &text[..]),
                };
                let (digits, unit) = match rest.as_bytes().last() {
                    Some(b'c') => (&rest[..rest.len() - 1], 1),
                    Some(b'k') => (&rest[..rest.len() - 1], 1024),
                    Some(b'M') => (&rest[..rest.len() - 1], 1024 * 1024),
                    _ => (rest, 512),
                };
                Expr::Size(sign, number(digits)? as u64, unit)
            }
            "-empty" => Expr::Empty,
            "-true" => Expr::True,
            "-maxdepth" => {
                self.max_depth = number(&self.next(&word)?)?.min(MAX_DEPTH);
                Expr::True
            }
            "-mindepth" => {
                self.min_depth = number(&self.next(&word)?)?;
                Expr::True
            }
            "-print" | "-print0" => {
                self.acts = true;
                Expr::Print(if word == "-print" { b'\n' } else { 0 })
            }
            "-delete" => {
                self.acts = true;
                Expr::Delete
            }
            "-prune" => Expr::Prune,
            "-exec" => {
                let mut command = Vec::new();
                let batch = loop {
                    let part = self.next("-exec")?;
                    if part == ";" {
                        break false;
                    }
                    if part == "+" && command.last().is_some_and(|c| c == "{}") {
                        command.pop();
                        break true;
                    }
                    command.push(part);
                };
                if command.is_empty() {
                    return Err("-exec needs a command".into());
                }
                self.acts = true;
                self.execs += 1;
                Expr::Exec { command, batch, id: self.execs - 1 }
            }
            other => return Err(format!("unknown expression '{other}'")),
        })
    }
}

struct Walk {
    max_depth: usize,
    min_depth: usize,
    /// -delete: a folder's contents are looked at before the folder.
    depth_first: bool,
    batches: Vec<(Vec<String>, Vec<String>)>,
    status: i32,
    pruned: bool,
    /// The start point of the walk as given, and with the links before its last name resolved: `-delete`
    /// removes below the latter.
    start: String,
    real: String,
}

impl Walk {
    fn fail(&mut self, run: &mut Run, message: &str) {
        run.warn(message);
        self.status = 1;
    }

    fn execute(&mut self, run: &mut Run, args: &[String]) -> bool {
        run.flush();
        match run.sys.run(args) {
            Ok(status) => status == 0,
            Err(e) => {
                self.fail(run, &format!("{}: {}", args[0], e.0));
                false
            }
        }
    }

    fn holds(&mut self, run: &mut Run, e: &Expr, path: &str, meta: &Meta) -> bool {
        match e {
            Expr::True => true,
            Expr::Name { pattern, path: whole, ignore_case } => {
                let base = path.trim_end_matches('/').rsplit('/').next().unwrap_or(path);
                let subject = if *whole { path } else if base.is_empty() { path } else { base };
                let subject = if *ignore_case { subject.to_lowercase() } else { subject.to_string() };
                glob(pattern, &subject.chars().collect::<Vec<_>>())
            }
            Expr::Type(t) => match t {
                'd' => meta.is_dir,
                'l' => meta.is_link,
                _ => !meta.is_dir && !meta.is_link,
            },
            Expr::Size(sign, count, unit) => {
                // the size in units, rounded up, as find counts it
                let size = meta.size.div_ceil(*unit);
                match sign {
                    1 => size > *count,
                    -1 => size < *count,
                    _ => size == *count,
                }
            }
            Expr::Empty => {
                if meta.is_dir {
                    run.sys.read_dir(path).is_ok_and(|e| e.is_empty())
                } else {
                    meta.size == 0
                }
            }
            Expr::Print(end) => {
                run.print(path.as_bytes());
                run.print(&[*end]);
                true
            }
            // "." and ".." name nothing that can be removed: left alone, as other finds do
            Expr::Delete if split_entry(path).is_none() => true,
            // "link/" names the folder behind a link: it is emptied, but removing it would leave the link dangling
            Expr::Delete if path == self.start && path.ends_with('/') && self.is_link(run, path.trim_end_matches('/')) => {
                self.fail(run, &format!("{path}: is a symbolic link, the folder it leads to was not removed"));
                false
            }
            Expr::Delete => match run.sys.remove_exact(&self.real_of(path)) {
                Ok(()) => true,
                Err(e) => {
                    self.fail(run, &format!("{path}: {}", e.0));
                    false
                }
            },
            Expr::Prune => {
                self.pruned = true;
                true
            }
            Expr::Exec { command, batch: false, .. } => {
                let args: Vec<String> = command.iter().map(|c| c.replace("{}", path)).collect();
                self.execute(run, &args)
            }
            Expr::Exec { command, batch: true, id } => {
                if self.batches.len() <= *id {
                    self.batches.resize_with(*id + 1, Default::default);
                }
                self.batches[*id].0.clone_from(command);
                self.batches[*id].1.push(path.to_string());
                if self.batches[*id].1.len() >= BATCH {
                    self.flush_batch(run, *id);
                }
                true
            }
            Expr::Not(a) => !self.holds(run, a, path, meta),
            Expr::And(a, b) => self.holds(run, a, path, meta) && self.holds(run, b, path, meta),
            Expr::Or(a, b) => self.holds(run, a, path, meta) || self.holds(run, b, path, meta),
        }
    }

    fn flush_batch(&mut self, run: &mut Run, id: usize) {
        let (mut args, names) = (self.batches[id].0.clone(), core::mem::take(&mut self.batches[id].1));
        if names.is_empty() {
            return;
        }
        args.extend(names);
        if !self.execute(run, &args) {
            self.status = 1;
        }
    }

    fn is_link(&self, run: &mut Run, path: &str) -> bool {
        run.sys.stat(path).ok().flatten().is_some_and(|m| m.is_link)
    }

    /// `path`, which lies below the start of the walk, as it was when the walk began: without links.
    fn real_of(&self, path: &str) -> String {
        match path.strip_prefix(self.start.as_str()).map(|below| below.trim_start_matches('/')) {
            Some("") => self.real.clone(),
            Some(below) => format!("{}/{below}", self.real.trim_end_matches('/')),
            None => String::from(path),
        }
    }

    fn visit(&mut self, run: &mut Run, e: &Expr, path: &str, depth: usize) {
        if run.write_failed {
            return;
        }
        let meta = match run.sys.stat(path) {
            Ok(Some(m)) => m,
            Ok(None) => return self.fail(run, &format!("{path}: No such file or directory")),
            Err(err) => return self.fail(run, &format!("{path}: {}", err.0)),
        };
        self.pruned = false;
        if !self.depth_first && depth >= self.min_depth {
            self.holds(run, e, path, &meta);
        }
        if meta.is_dir && depth < self.max_depth && !self.pruned {
            match run.sys.read_dir(path) {
                Ok(mut entries) => {
                    entries.sort();
                    for (name, is_dir) in entries {
                        let child = format!("{path}{}{name}", if path.ends_with('/') { "" } else { "/" });
                        if is_dir && depth + 1 >= MAX_DEPTH {
                            self.fail(run, &format!("{child}: directories nested too deeply (max {MAX_DEPTH} levels), not entered"));
                        }
                        self.visit(run, e, &child, depth + 1);
                    }
                }
                Err(err) => self.fail(run, &format!("{path}: {}", err.0)),
            }
        }
        if self.depth_first && depth >= self.min_depth {
            self.holds(run, e, path, &meta);
        }
    }
}

/// `find [path...] [expression]`
pub fn find(run: &mut Run, args: &[String]) -> i32 {
    let start = args.iter().position(|a| a == "!" || a == "(" || a.starts_with('-')).unwrap_or(args.len());
    let mut paths = args[..start].to_vec();
    if paths.is_empty() {
        paths.push(".".into());
    }
    let mut parser =
        Parser { words: &args[start..], at: 0, depth: 0, max_depth: MAX_DEPTH, min_depth: 0, acts: false, execs: 0 };
    let parsed = if parser.words.is_empty() { Ok(Expr::True) } else { parser.or() };
    let mut expression = match parsed {
        Ok(e) if parser.at == parser.words.len() => e,
        Ok(_) => {
            run.warn("unexpected )");
            return 1;
        }
        Err(e) => {
            run.warn(&e);
            return 1;
        }
    };
    if !parser.acts {
        expression = Expr::And(Box::new(expression), Box::new(Expr::Print(b'\n')));
    }
    let depth_first = args[start..].iter().any(|a| a == "-delete");
    let mut walk = Walk {
        max_depth: parser.max_depth,
        min_depth: parser.min_depth,
        depth_first,
        batches: Vec::new(),
        status: 0,
        pruned: false,
        start: String::new(),
        real: String::new(),
    };
    for path in &paths {
        walk.start = path.clone();
        if depth_first {
            walk.real = run.sys.real_path(path);
        }
        walk.visit(run, &expression, path, 0);
    }
    for id in 0..walk.batches.len() {
        walk.flush_batch(run, id);
    }
    walk.status
}
