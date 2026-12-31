//! grep. A single plain word is looked for in whole blocks; everything else goes line by line through the
//! regular expressions of rust/posixre.

use crate::{Run, Stream};
use alloc::collections::VecDeque;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use posixre::{Match, Regex, Syntax};

const BLOCK: usize = 64 * 1024;
/// A longer line is taken in pieces.
const MAX_LINE: usize = 1024 * 1024;
/// Folder levels followed by -r.
const MAX_DEPTH: usize = 32;
/// Lines of context at most (-A, -B, -C).
const MAX_CONTEXT: usize = 1000;

#[derive(Default)]
struct Options {
    invert: bool,
    count: bool,
    number: bool,
    list: bool,
    list_without: bool,
    quiet: bool,
    only: bool,
    word: bool,
    whole_line: bool,
    recursive: bool,
    with_name: Option<bool>,
    silent: bool,
    before: usize,
    after: usize,
    max: Option<u64>,
}

enum Matcher {
    /// One plain word, nothing about case or position: the fast way.
    Word(Vec<u8>),
    Patterns(Vec<Regex>),
}

struct Grep {
    options: Options,
    matcher: Matcher,
    names: bool,
    found: bool,
    failed: bool,
    /// A group of context lines has been written: the next one is set off with "--".
    group: bool,
}

/// The first place of `needle` in `hay`.
fn find(hay: &[u8], needle: &[u8]) -> Option<usize> {
    let (&first, rest) = needle.split_first()?;
    let mut at = 0;
    while at + needle.len() <= hay.len() {
        at += hay[at..=hay.len() - needle.len()].iter().position(|&b| b == first)?;
        if hay[at + 1..at + needle.len()] == *rest {
            return Some(at);
        }
        at += 1;
    }
    None
}

fn word_character(c: u32) -> bool {
    char::from_u32(c).is_some_and(|c| c.is_alphanumeric() || c == '_')
}

/// Is what `m` covers a word of its own?
fn bounded(line: &[u8], m: &Match) -> bool {
    let after = posixre::char_at(line, m.end()).is_some_and(|(c, _)| word_character(c));
    let mut start = m.start();
    while start > 0 && line[start - 1] & 0xc0 == 0x80 {
        start -= 1;
    }
    let before = start.checked_sub(1).is_some_and(|mut i| {
        while i > 0 && line[i] & 0xc0 == 0x80 {
            i -= 1;
        }
        posixre::char_at(line, i).is_some_and(|(c, _)| word_character(c))
    });
    !before && !after
}

impl Grep {
    /// The first match at or after `from` that meets -w and -x.
    fn match_at(&self, line: &[u8], from: usize) -> Option<(usize, usize)> {
        let Matcher::Patterns(patterns) = &self.matcher else {
            let Matcher::Word(word) = &self.matcher else { return None };
            let at = find(line.get(from..)?, word)? + from;
            return Some((at, at + word.len()));
        };
        let mut best: Option<(usize, usize)> = None;
        for regex in patterns {
            let mut at = from;
            while let Some(m) = regex.find_at(line, at) {
                let fits = (!self.options.word || (bounded(line, &m) && m.end() > m.start()))
                    && (!self.options.whole_line || (m.start() == 0 && m.end() == line.len()));
                if fits {
                    if best.is_none_or(|b| m.start() < b.0 || (m.start() == b.0 && m.end() > b.1)) {
                        best = Some((m.start(), m.end()));
                    }
                    break;
                }
                if self.options.whole_line || m.start() >= line.len() {
                    break;
                }
                at = m.start() + posixre::char_at(line, m.start()).map_or(1, |(_, n)| n);
            }
        }
        best
    }

    fn selected(&self, line: &[u8]) -> bool {
        self.match_at(line, 0).is_some() != self.options.invert
    }

    /// One line of output; `mark` is ':' for a selected line and '-' for context.
    fn emit(&self, run: &mut Run, name: &str, number: u64, mark: u8, text: &[u8]) {
        if self.names {
            run.print(name.as_bytes());
            run.print(&[mark]);
        }
        if self.options.number {
            run.print(format!("{number}").as_bytes());
            run.print(&[mark]);
        }
        run.print(text);
        run.print(b"\n");
    }

    fn input(&mut self, run: &mut Run, name: &str, stream: &mut dyn Stream) {
        let quiet_lines = self.options.count || self.options.list || self.options.list_without || self.options.quiet;
        let fast = matches!(self.matcher, Matcher::Word(_))
            && !(self.options.invert || self.options.number || self.options.only)
            && self.options.before == 0
            && self.options.after == 0;
        let mut data: Vec<u8> = Vec::new();
        let mut chunk = alloc::vec![0u8; BLOCK];
        let (mut hits, mut number, mut after_left, mut last_shown) = (0u64, 0u64, 0usize, 0u64);
        let mut before: VecDeque<Vec<u8>> = VecDeque::new();
        let mut ended = false;
        while !ended && !run.write_failed {
            match stream.read(&mut chunk) {
                Ok(0) => ended = true,
                Ok(n) => data.extend_from_slice(&chunk[..n]),
                Err(e) => {
                    if !self.options.silent {
                        run.warn(&format!("{name}: {}", e.0));
                    }
                    self.failed = true;
                    break;
                }
            }
            // only whole lines, unless this is the end or a line that will not end
            let complete = if ended || (data.len() > MAX_LINE && !data.contains(&b'\n')) {
                data.len()
            } else {
                data.iter().rposition(|&b| b == b'\n').map_or(0, |i| i + 1)
            };
            let mut at = 0;
            while at < complete {
                if self.options.max.is_some_and(|m| hits >= m) && after_left == 0 {
                    ended = true;
                    break;
                }
                if fast {
                    // jump to the next line that has the word
                    let Matcher::Word(word) = &self.matcher else { break };
                    let Some(hit) = find(&data[at..complete], word) else { break };
                    at += data[at..at + hit].iter().rposition(|&b| b == b'\n').map_or(0, |i| i + 1);
                }
                let end = data[at..complete].iter().position(|&b| b == b'\n').map_or(complete, |i| at + i);
                let line = &data[at..end];
                at = end + 1;
                number += 1;
                let room = self.options.max.is_none_or(|m| hits < m);
                if room && (fast || self.selected(line)) {
                    hits += 1;
                    if quiet_lines {
                        if self.options.list || self.options.quiet || self.options.list_without {
                            ended = true;
                            break;
                        }
                        continue;
                    }
                    let context = self.options.before > 0 || self.options.after > 0;
                    let first = number - before.len() as u64;
                    if context && self.group && (last_shown == 0 || first > last_shown + 1) {
                        run.print(b"--\n");
                    }
                    for (i, earlier) in before.iter().enumerate() {
                        self.emit(run, name, first + i as u64, b'-', earlier);
                    }
                    before.clear();
                    if self.options.only && !self.options.invert {
                        let mut from = 0;
                        while let Some((a, b)) = self.match_at(line, from) {
                            if b > a {
                                self.emit(run, name, number, b':', &line[a..b]);
                            }
                            from = if b > a { b } else { b + 1 };
                            if from > line.len() {
                                break;
                            }
                        }
                    } else if !self.options.only {
                        self.emit(run, name, number, b':', line);
                    }
                    self.group = true;
                    last_shown = number;
                    after_left = self.options.after;
                } else if after_left > 0 {
                    after_left -= 1;
                    last_shown = number;
                    self.emit(run, name, number, b'-', line);
                } else if self.options.before > 0 {
                    before.push_back(line.to_vec());
                    if before.len() > self.options.before {
                        before.pop_front();
                    }
                }
            }
            data.drain(..complete);
        }
        self.found |= hits > 0;
        if self.options.quiet {
            return;
        }
        if (self.options.list && hits > 0) || (self.options.list_without && hits == 0) {
            run.print(format!("{name}\n").as_bytes());
        } else if self.options.count && !self.options.list && !self.options.list_without {
            if self.names {
                run.print(format!("{name}:").as_bytes());
            }
            run.print(format!("{hits}\n").as_bytes());
        }
    }

    fn path(&mut self, run: &mut Run, path: &str, depth: usize) {
        if run.write_failed || (self.options.quiet && self.found) {
            return;
        }
        // as `grep -r`: a link met in a folder is not read through; one named on the command line is
        if depth > 0 && run.sys.stat(path).is_ok_and(|m| m.is_some_and(|m| m.is_link)) {
            return;
        }
        if path != "-" && run.sys.stat(path).is_ok_and(|m| m.is_some_and(|m| m.is_dir)) {
            if !self.options.recursive {
                if !self.options.silent {
                    run.warn(&format!("{path}: Is a directory"));
                }
                self.failed = true;
                return;
            }
            if depth >= MAX_DEPTH {
                run.warn(&format!("{path}: directories nested too deeply (max {MAX_DEPTH})"));
                self.failed = true;
                return;
            }
            match run.sys.read_dir(path) {
                Ok(mut entries) => {
                    entries.sort();
                    for (name, _) in entries {
                        let child = format!("{}/{name}", path.trim_end_matches('/'));
                        self.path(run, &child, depth + 1);
                    }
                }
                Err(e) => {
                    run.warn(&format!("{path}: {}", e.0));
                    self.failed = true;
                }
            }
            return;
        }
        let name = if path == "-" { "(standard input)" } else { path };
        match run.input(path) {
            Ok(mut stream) => self.input(run, name, stream.as_mut()),
            Err(e) => {
                if !self.options.silent {
                    run.warn(&format!("{path}: {}", e.0));
                }
                self.failed = true;
            }
        }
    }
}

/// `-F`: the pattern as an expression that matches it literally.
fn literal(pattern: &str) -> String {
    let mut out = String::new();
    for c in pattern.chars() {
        if "\\^$.*[]".contains(c) {
            out.push('\\');
        }
        out.push(c);
    }
    out
}

const USAGE: &str = "usage: grep [-EFHLchilnoqrsvwx] [-A n] [-B n] [-C n] [-m n] [-e pattern] [-f file] [pattern] [file...]";

pub fn grep(run: &mut Run, args: &[String]) -> i32 {
    // long options scripts add for colour are accepted and ignored
    let args: Vec<String> = args.iter().filter(|a| !a.starts_with("--color") && !a.starts_with("--colour")).cloned().collect();
    let parsed = match crate::args::parse(&args, "EFHLchilnoqrRsvwx", "ABCefm") {
        Ok(p) => p,
        Err(e) => {
            run.warn(&e);
            return 2;
        }
    };
    let mut options = Options {
        invert: parsed.has('v'),
        count: parsed.has('c'),
        number: parsed.has('n'),
        list: parsed.has('l'),
        list_without: parsed.has('L'),
        quiet: parsed.has('q'),
        only: parsed.has('o'),
        word: parsed.has('w'),
        whole_line: parsed.has('x'),
        recursive: parsed.has('r') || parsed.has('R'),
        silent: parsed.has('s'),
        ..Options::default()
    };
    let (extended, fixed, ignore_case) = (parsed.has('E'), parsed.has('F'), parsed.has('i'));
    let mut patterns: Vec<String> = Vec::new();
    for (flag, value) in &parsed.flags {
        let number = value.parse::<usize>().ok().filter(|&n| n <= MAX_CONTEXT);
        match (flag, number) {
            ('A', Some(n)) => options.after = n,
            ('B', Some(n)) => options.before = n,
            ('C', Some(n)) => (options.before, options.after) = (n, n),
            ('m', _) if value.parse::<u64>().is_ok() => options.max = value.parse().ok(),
            ('A' | 'B' | 'C' | 'm', _) => {
                run.warn(&format!("invalid number '{value}'"));
                return 2;
            }
            ('H', _) => options.with_name = Some(true),
            ('h', _) => options.with_name = Some(false),
            ('e', _) => patterns.extend(value.split('\n').map(String::from)),
            ('f', _) => match run.read_all(value) {
                Ok(text) => patterns.extend(String::from_utf8_lossy(&text).lines().map(String::from)),
                Err(e) => {
                    run.warn(&format!("{value}: {}", e.0));
                    return 2;
                }
            },
            _ => {}
        }
    }
    let mut operands = parsed.operands.clone();
    if patterns.is_empty() && !parsed.has('e') && !parsed.has('f') {
        if operands.is_empty() {
            run.warn(USAGE);
            return 2;
        }
        patterns.extend(operands.remove(0).split('\n').map(String::from));
    }
    let special = if extended { "^$.*[]\\+?(){}|" } else { "^$.*[\\" };
    let plain = patterns.len() == 1
        && !patterns[0].is_empty()
        && (fixed || !patterns[0].contains(|c| special.contains(c)))
        && !(ignore_case || options.word || options.whole_line);
    let matcher = if plain {
        Matcher::Word(patterns[0].clone().into_bytes())
    } else {
        let mut compiled = Vec::new();
        for pattern in &patterns {
            let text = if fixed { literal(pattern) } else { pattern.to_string() };
            match Regex::new(&text, Syntax { extended: extended && !fixed, ignore_case }) {
                Ok(r) => compiled.push(r),
                Err(e) => {
                    run.warn(&format!("{pattern}: {}", e.message()));
                    return 2;
                }
            }
        }
        Matcher::Patterns(compiled)
    };
    let mut files = operands;
    if files.is_empty() {
        files.push(if options.recursive { ".".into() } else { "-".into() });
    }
    let names = options.with_name.unwrap_or(files.len() > 1 || options.recursive);
    let mut grep = Grep { options, matcher, names, found: false, failed: false, group: false };
    for file in &files {
        grep.path(run, file, 0);
    }
    match (grep.found, grep.failed) {
        (true, _) if grep.options.quiet => 0,
        (_, true) => 2,
        (true, false) => 0,
        (false, false) => 1,
    }
}
