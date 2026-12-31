//! sed: the script is parsed once into a list of commands, then run over the input line by line. One line is
//! read ahead, so that the address `$` is known.

use crate::lines::Lines;
use crate::Run;
use alloc::collections::VecDeque;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use posixre::{Match, Regex, Syntax};

/// The most the pattern or the hold space may hold.
const MAX_SPACE: usize = 16 * 1024 * 1024;
const MAX_COMMANDS: usize = 2000;

enum Address {
    Line(u64),
    Last,
    /// An index into the expressions; `None`: the one used last.
    Matches(Option<usize>),
    /// Only as the second address: so many lines after the first.
    Plus(u64),
}

struct Substitute {
    regex: Option<usize>,
    replacement: Vec<u8>,
    /// From which match on; with `global`, all that follow too.
    nth: usize,
    global: bool,
    print: bool,
}

enum Action {
    Open(usize),
    Close,
    Substitute(Substitute),
    Translate(Vec<char>, Vec<char>),
    /// A command that is its letter: p P d D q Q = h H g G x n N
    Plain(u8),
    Append(Vec<u8>),
    Insert(Vec<u8>),
    Change(Vec<u8>),
    Branch(String, usize),
    Test(String, usize),
    Label(String),
}

struct Command {
    from: Option<Address>,
    to: Option<Address>,
    negated: bool,
    action: Action,
    /// Inside a range; the line at which a `+N` range ends.
    active: Option<u64>,
}

struct Script {
    commands: Vec<Command>,
    regexes: Vec<Regex>,
}

struct Parser<'a> {
    text: &'a [u8],
    at: usize,
    syntax: Syntax,
    script: Script,
}

impl Parser<'_> {
    fn peek(&self) -> Option<u8> {
        self.text.get(self.at).copied()
    }

    fn take(&mut self) -> Option<u8> {
        let b = self.peek()?;
        self.at += 1;
        Some(b)
    }

    fn blanks(&mut self) {
        while matches!(self.peek(), Some(b' ' | b'\t')) {
            self.at += 1;
        }
    }

    fn number(&mut self) -> u64 {
        let mut n = 0u64;
        while let Some(d @ b'0'..=b'9') = self.peek() {
            n = n.saturating_mul(10).saturating_add(u64::from(d - b'0'));
            self.at += 1;
        }
        n
    }

    /// Text up to the next `delimiter` that is not escaped. An escaped delimiter loses its backslash; other
    /// escapes are kept. In a pattern the delimiter inside `[...]` is part of the set.
    fn delimited(&mut self, delimiter: u8, pattern: bool) -> Result<String, String> {
        let mut out = Vec::new();
        let mut set = 0; // bytes into a [...] set, 0 when outside
        loop {
            let b = self.take().filter(|&b| b != b'\n').ok_or("unterminated expression")?;
            if b == delimiter && set == 0 {
                return String::from_utf8(out).map_err(|_| "not text".into());
            }
            if b == b'\\' {
                let next = self.take().ok_or("unterminated expression")?;
                if next != delimiter {
                    out.push(b'\\');
                }
                out.push(next);
                if set > 0 {
                    set += 2;
                }
                continue;
            }
            if pattern {
                if set == 0 {
                    set = usize::from(b == b'[');
                } else if b == b']' && set > 1 && !(set == 2 && out.last() == Some(&b'^')) {
                    set = 0;
                } else if b == b'[' && matches!(self.peek(), Some(b':' | b'.' | b'=')) {
                    // a named class: up to its ]
                    out.push(b);
                    while let Some(c) = self.take() {
                        out.push(c);
                        if c == b']' {
                            break;
                        }
                    }
                    set += 1;
                    continue;
                } else {
                    set += 1;
                }
            }
            out.push(b);
        }
    }

    fn regex(&mut self, pattern: &str, ignore_case: bool) -> Result<Option<usize>, String> {
        if pattern.is_empty() {
            return Ok(None);
        }
        let syntax = Syntax { ignore_case, ..self.syntax };
        let regex = Regex::new(pattern, syntax).map_err(|e| format!("{pattern}: {}", e.message()))?;
        self.script.regexes.push(regex);
        Ok(Some(self.script.regexes.len() - 1))
    }

    fn address(&mut self) -> Result<Option<Address>, String> {
        Ok(match self.peek() {
            Some(b'0'..=b'9') => Some(Address::Line(self.number())),
            Some(b'$') => {
                self.at += 1;
                Some(Address::Last)
            }
            Some(b'+') => {
                self.at += 1;
                Some(Address::Plus(self.number()))
            }
            Some(open @ (b'/' | b'\\')) => {
                self.at += 1;
                let delimiter = if open == b'/' { b'/' } else { self.take().ok_or("unterminated address")? };
                let pattern = self.delimited(delimiter, true)?;
                let ignore_case = self.peek() == Some(b'I');
                self.at += usize::from(ignore_case);
                Some(Address::Matches(self.regex(&pattern, ignore_case)?))
            }
            _ => None,
        })
    }

    /// The text of `a`, `i` and `c`: the rest of the line, or lines joined by a trailing backslash.
    fn text(&mut self) -> Vec<u8> {
        self.blanks();
        if self.peek() == Some(b'\\') {
            self.at += 1;
            if self.peek() == Some(b'\n') {
                self.at += 1;
            }
        }
        let mut out = Vec::new();
        while let Some(b) = self.take() {
            match b {
                b'\n' => break,
                b'\\' => match self.take() {
                    Some(b't') => out.push(b'\t'),
                    Some(next) => out.push(next),
                    None => break,
                },
                b => out.push(b),
            }
        }
        out
    }

    fn label(&mut self) -> String {
        self.blanks();
        let start = self.at;
        while self.peek().is_some_and(|b| !matches!(b, b';' | b'\n' | b'}' | b' ')) {
            self.at += 1;
        }
        String::from_utf8_lossy(&self.text[start..self.at]).into_owned()
    }

    fn substitute(&mut self) -> Result<Action, String> {
        let delimiter = self.take().filter(|&d| d != b'\n' && d != b'\\').ok_or("unterminated s")?;
        let pattern = self.delimited(delimiter, true)?;
        // a replacement may continue on the next line after a backslash
        let mut replacement = Vec::new();
        loop {
            match self.take() {
                None | Some(b'\n') => return Err("unterminated s".into()),
                Some(b) if b == delimiter => break,
                Some(b'\\') => {
                    let next = self.take().ok_or("unterminated s")?;
                    if next != delimiter {
                        replacement.push(b'\\');
                    }
                    replacement.push(next);
                }
                Some(b) => replacement.push(b),
            }
        }
        let mut s = Substitute { regex: None, replacement, nth: 1, global: false, print: false };
        let mut ignore_case = false;
        while let Some(flag) = self.peek() {
            match flag {
                b'g' => s.global = true,
                b'p' => s.print = true,
                b'i' | b'I' => ignore_case = true,
                b'1'..=b'9' => {
                    s.nth = self.number().min(100_000) as usize;
                    continue;
                }
                b';' | b'\n' | b'}' | b' ' | b'\t' | b'#' => break,
                other => return Err(format!("unknown flag of s: '{}'", other as char)),
            }
            self.at += 1;
        }
        s.regex = self.regex(&pattern, ignore_case)?;
        Ok(Action::Substitute(s))
    }

    fn translate(&mut self) -> Result<Action, String> {
        let delimiter = self.take().ok_or("unterminated y")?;
        let mut side = || -> Result<Vec<char>, String> {
            let text = self.delimited(delimiter, false)?;
            let mut out = Vec::new();
            let mut chars = text.chars();
            while let Some(c) = chars.next() {
                out.push(match c {
                    '\\' => match chars.next() {
                        Some('n') => '\n',
                        Some('t') => '\t',
                        Some(other) => other,
                        None => '\\',
                    },
                    c => c,
                });
            }
            Ok(out)
        };
        let (from, to) = (side()?, side()?);
        if from.len() != to.len() {
            return Err("strings for y are of different lengths".into());
        }
        Ok(Action::Translate(from, to))
    }

    fn parse(mut self) -> Result<Script, String> {
        let mut open: Vec<usize> = Vec::new();
        loop {
            while matches!(self.peek(), Some(b' ' | b'\t' | b'\n' | b';')) {
                self.at += 1;
            }
            match self.peek() {
                None => break,
                Some(b'#') => {
                    while self.take().is_some_and(|b| b != b'\n') {}
                    continue;
                }
                _ => {}
            }
            if self.script.commands.len() >= MAX_COMMANDS {
                return Err("script too long".into());
            }
            let from = self.address()?;
            let mut to = None;
            if from.is_some() && self.peek() == Some(b',') {
                self.at += 1;
                self.blanks();
                to = Some(self.address()?.ok_or("expected an address after ','")?);
            }
            if matches!(from, Some(Address::Plus(_))) || matches!(from, Some(Address::Line(0))) {
                return Err("invalid first address".into());
            }
            self.blanks();
            let mut negated = false;
            while self.peek() == Some(b'!') {
                negated = true;
                self.at += 1;
                self.blanks();
            }
            let letter = self.take().ok_or("missing command")?;
            let index = self.script.commands.len();
            let action = match letter {
                b'{' => {
                    open.push(index);
                    Action::Open(0)
                }
                b'}' => {
                    let start = open.pop().ok_or("unexpected '}'")?;
                    self.script.commands[start].action = Action::Open(index);
                    Action::Close
                }
                b's' => self.substitute()?,
                b'y' => self.translate()?,
                b'p' | b'P' | b'd' | b'D' | b'q' | b'Q' | b'=' | b'h' | b'H' | b'g' | b'G' | b'x' | b'n' | b'N' => {
                    Action::Plain(letter)
                }
                b'a' => Action::Append(self.text()),
                b'i' => Action::Insert(self.text()),
                b'c' => Action::Change(self.text()),
                b'b' => Action::Branch(self.label(), 0),
                b't' => Action::Test(self.label(), 0),
                b':' => Action::Label(self.label()),
                other => return Err(format!("unknown command: '{}'", other as char)),
            };
            let ends_line = !matches!(action, Action::Open(_) | Action::Append(_) | Action::Insert(_) | Action::Change(_));
            self.script.commands.push(Command { from, to, negated, action, active: None });
            if ends_line {
                self.blanks();
                if self.peek().is_some_and(|b| !matches!(b, b';' | b'\n' | b'}' | b'#')) {
                    return Err("extra characters after command".into());
                }
            }
        }
        if !open.is_empty() {
            return Err("unmatched '{'".into());
        }
        // where each branch goes
        for i in 0..self.script.commands.len() {
            let (Action::Branch(name, _) | Action::Test(name, _)) = &self.script.commands[i].action else { continue };
            let target = if name.is_empty() {
                self.script.commands.len()
            } else {
                self.script
                    .commands
                    .iter()
                    .position(|c| matches!(&c.action, Action::Label(l) if l == name))
                    .ok_or_else(|| format!("can't find label '{name}'"))?
            };
            if let Action::Branch(_, to) | Action::Test(_, to) = &mut self.script.commands[i].action {
                *to = target;
            }
        }
        Ok(self.script)
    }
}

/// The replacement of one match: `&`, `\1`..`\9`, `\n`, `\t`, and the case changes `\U \L \u \l \E`.
fn expand(out: &mut Vec<u8>, template: &[u8], line: &[u8], m: &Match) {
    // the case of what follows: all of it, and the next character only
    let (mut all, mut next): (Option<bool>, Option<bool>) = (None, None);
    let put = |out: &mut Vec<u8>, bytes: &[u8], all: &Option<bool>, next: &mut Option<bool>| {
        if all.is_none() && next.is_none() {
            return out.extend_from_slice(bytes);
        }
        for c in String::from_utf8_lossy(bytes).chars() {
            match next.take().or(*all) {
                Some(true) => c.to_uppercase().for_each(|u| out.extend_from_slice(u.encode_utf8(&mut [0; 4]).as_bytes())),
                Some(false) => c.to_lowercase().for_each(|l| out.extend_from_slice(l.encode_utf8(&mut [0; 4]).as_bytes())),
                None => out.extend_from_slice(c.encode_utf8(&mut [0; 4]).as_bytes()),
            }
        }
    };
    let group = |i| m.group(i).map_or(&line[0..0], |(a, b)| &line[a..b]);
    let mut i = 0;
    while i < template.len() {
        match template[i] {
            b'&' => put(out, group(0), &all, &mut next),
            b'\\' if i + 1 < template.len() => {
                i += 1;
                match template[i] {
                    d @ b'0'..=b'9' => put(out, group(usize::from(d - b'0')), &all, &mut next),
                    b'n' => out.push(b'\n'),
                    b't' => out.push(b'\t'),
                    b'U' => all = Some(true),
                    b'L' => all = Some(false),
                    b'E' => all = None,
                    b'u' => next = Some(true),
                    b'l' => next = Some(false),
                    b'\n' => out.push(b'\n'),
                    other => put(out, &[other], &all, &mut next),
                }
            }
            b => {
                // a whole character at once, for the case changes
                let n = posixre::char_at(template, i).map_or(1, |(_, n)| n);
                put(out, template.get(i..i + n).unwrap_or(&[b]), &all, &mut next);
                i += n - 1;
            }
        }
        i += 1;
    }
}

/// The new line, if anything was replaced.
fn substitute(s: &Substitute, regex: &Regex, line: &[u8]) -> Option<Vec<u8>> {
    let mut out = Vec::new();
    let (mut copied, mut from, mut count, mut last_end) = (0, 0, 0, usize::MAX);
    let mut changed = false;
    while from <= line.len() && out.len() < MAX_SPACE {
        let Some(m) = regex.find_at(line, from) else { break };
        let empty = m.start() == m.end();
        let step = |at: usize| at + posixre::char_at(line, at).map_or(1, |(_, n)| n);
        // no empty match right where the last one ended
        if empty && m.start() == last_end {
            from = step(m.start());
            continue;
        }
        count += 1;
        last_end = m.end();
        if count >= s.nth {
            out.extend_from_slice(&line[copied..m.start()]);
            expand(&mut out, &s.replacement, line, &m);
            copied = m.end();
            changed = true;
            if !s.global {
                break;
            }
        }
        from = if empty { step(m.end()) } else { m.end() };
    }
    if changed {
        out.extend_from_slice(&line[copied..]);
    }
    changed.then_some(out)
}

/// The input: the files one after the other, read one line ahead.
struct Input {
    files: VecDeque<String>,
    current: Option<Lines>,
    ahead: Option<(Vec<u8>, bool)>,
    failed: bool,
}

impl Input {
    fn read(&mut self, run: &mut Run) -> Option<(Vec<u8>, bool)> {
        let mut line = Vec::new();
        loop {
            if let Some(lines) = self.current.as_mut() {
                match lines.next(&mut line) {
                    Ok(true) => return Some((line, lines.ended_line())),
                    Ok(false) => self.current = None,
                    Err(e) => {
                        run.warn(&e.0);
                        self.failed = true;
                        self.current = None;
                    }
                }
                continue;
            }
            let file = self.files.pop_front()?;
            match run.input(&file) {
                Ok(s) => self.current = Some(Lines::new(s)),
                Err(e) => {
                    run.warn(&format!("can't read {file}: {}", e.0));
                    self.failed = true;
                }
            }
        }
    }

    fn start(run: &mut Run, files: Vec<String>) -> Input {
        let mut input = Input { files: files.into(), current: None, ahead: None, failed: false };
        input.ahead = input.read(run);
        input
    }

    /// The next line and whether it had a line end.
    fn next(&mut self, run: &mut Run) -> Option<(Vec<u8>, bool)> {
        let line = self.ahead.take()?;
        self.ahead = self.read(run);
        Some(line)
    }

    fn at_last(&self) -> bool {
        self.ahead.is_none()
    }
}

/// Where the output goes: the standard output, or the new contents of a file edited in place.
enum Output {
    Standard,
    File(Vec<u8>),
}

impl Output {
    fn put(&mut self, run: &mut Run, data: &[u8]) {
        match self {
            Output::Standard => run.print(data),
            Output::File(all) => all.extend_from_slice(data),
        }
    }
}

struct Machine<'a> {
    script: &'a mut Script,
    quiet: bool,
    pattern: Vec<u8>,
    hold: Vec<u8>,
    number: u64,
    /// The expression used last, for `//`.
    last: Option<usize>,
    /// Text of `a`, written after the line.
    appended: Vec<u8>,
    substituted: bool,
    /// The line had a line end; without one the output has none either.
    newline: bool,
    status: i32,
    quit: bool,
}

impl<'a> Machine<'a> {
    fn new(script: &'a mut Script, quiet: bool) -> Machine<'a> {
        Machine {
            script,
            quiet,
            pattern: Vec::new(),
            hold: Vec::new(),
            number: 0,
            last: None,
            appended: Vec::new(),
            substituted: false,
            newline: true,
            status: 0,
            quit: false,
        }
    }

    fn print(&mut self, run: &mut Run, out: &mut Output, text_end: usize) {
        out.put(run, &self.pattern[..text_end]);
        if self.newline || text_end < self.pattern.len() {
            out.put(run, b"\n");
        }
    }

    fn matches(&mut self, run: &mut Run, address: &Address, last_line: bool) -> bool {
        match address {
            Address::Line(n) => self.number == *n,
            Address::Last => last_line,
            Address::Plus(_) => false,
            Address::Matches(index) => {
                let Some(i) = index.or(self.last) else {
                    run.warn("no previous regular expression");
                    self.status = 1;
                    self.quit = true;
                    return false;
                };
                self.last = Some(i);
                self.script.regexes[i].is_match(&self.pattern)
            }
        }
    }

    /// Whether command `i` applies to the current line, and whether that line ends its range.
    fn selected(&mut self, run: &mut Run, i: usize, last_line: bool) -> (bool, bool) {
        let from = self.script.commands[i].from.take();
        let to = self.script.commands[i].to.take();
        let result = match (&from, &to) {
            (None, _) => (true, true),
            (Some(a), None) => (self.matches(run, a, last_line), true),
            (Some(a), Some(b)) => match self.script.commands[i].active {
                Some(end) => {
                    let done = match b {
                        Address::Line(n) => self.number >= *n,
                        Address::Plus(_) => self.number >= end,
                        other => self.matches(run, other, last_line),
                    };
                    if done {
                        self.script.commands[i].active = None;
                    }
                    (true, done)
                }
                None => {
                    if self.matches(run, a, last_line) {
                        let end = match b {
                            Address::Plus(n) => self.number + n,
                            _ => 0,
                        };
                        let single = match b {
                            Address::Line(n) => *n <= self.number,
                            Address::Plus(n) => *n == 0,
                            _ => false,
                        };
                        self.script.commands[i].active = (!single).then_some(end);
                        (true, single)
                    } else {
                        (false, false)
                    }
                }
            },
        };
        self.script.commands[i].from = from;
        self.script.commands[i].to = to;
        let negated = self.script.commands[i].negated;
        (result.0 != negated, result.1)
    }

    /// One run of the script over the pattern space; true if the line is not to be printed.
    fn cycle(&mut self, run: &mut Run, input: &mut Input, out: &mut Output) -> bool {
        let mut i = 0;
        let mut steps = 0u64;
        while i < self.script.commands.len() && !self.quit && !run.write_failed {
            steps += 1;
            if steps % 100_000 == 0 {
                run.flush(); // a script that loops still shows what it wrote
            }
            let (applies, ends) = self.selected(run, i, input.at_last());
            if !applies {
                if let Action::Open(close) = self.script.commands[i].action {
                    i = close;
                }
                i += 1;
                continue;
            }
            let negated = self.script.commands[i].negated;
            let action = core::mem::replace(&mut self.script.commands[i].action, Action::Close);
            let mut next = i + 1;
            let mut finished = None; // Some(deleted): the cycle ends here
            match &action {
                Action::Open(_) | Action::Close | Action::Label(_) => {}
                Action::Substitute(s) => match s.regex.or(self.last) {
                    Some(r) => {
                        self.last = Some(r);
                        if let Some(new) = substitute(s, &self.script.regexes[r], &self.pattern) {
                            self.pattern = new;
                            self.substituted = true;
                            if s.print {
                                let end = self.pattern.len();
                                self.print(run, out, end);
                            }
                        }
                    }
                    None => {
                        run.warn("no previous regular expression");
                        self.status = 1;
                        self.quit = true;
                    }
                },
                Action::Translate(from, to) => {
                    let text = String::from_utf8_lossy(&self.pattern);
                    let new: String = text.chars().map(|c| from.iter().position(|&f| f == c).map_or(c, |i| to[i])).collect();
                    self.pattern = new.into_bytes();
                }
                Action::Append(text) => {
                    self.appended.extend_from_slice(text);
                    self.appended.push(b'\n');
                }
                Action::Insert(text) => {
                    out.put(run, text);
                    out.put(run, b"\n");
                }
                Action::Change(text) => {
                    // in a range the text replaces the whole of it, once
                    if ends || negated {
                        out.put(run, text);
                        out.put(run, b"\n");
                    }
                    finished = Some(true);
                }
                Action::Branch(_, to) => next = *to,
                Action::Test(_, to) => {
                    if core::mem::take(&mut self.substituted) {
                        next = *to;
                    }
                }
                Action::Plain(letter) => match letter {
                    b'p' => {
                        let end = self.pattern.len();
                        self.print(run, out, end);
                    }
                    b'P' => {
                        let end = self.pattern.iter().position(|&b| b == b'\n').unwrap_or(self.pattern.len());
                        self.print(run, out, end);
                    }
                    b'd' => finished = Some(true),
                    b'D' => {
                        match self.pattern.iter().position(|&b| b == b'\n') {
                            // start over with what is left, without reading
                            Some(end) => {
                                self.pattern.drain(..=end);
                                next = 0;
                            }
                            None => finished = Some(true),
                        }
                    }
                    b'q' | b'Q' => {
                        self.quit = true;
                        finished = Some(*letter == b'Q');
                    }
                    b'=' => out.put(run, format!("{}\n", self.number).as_bytes()),
                    b'h' => self.hold.clone_from(&self.pattern),
                    b'H' => {
                        self.hold.push(b'\n');
                        self.hold.extend_from_slice(&self.pattern);
                    }
                    b'g' => self.pattern.clone_from(&self.hold),
                    b'G' => {
                        self.pattern.push(b'\n');
                        self.pattern.extend_from_slice(&self.hold);
                    }
                    b'x' => core::mem::swap(&mut self.pattern, &mut self.hold),
                    b'n' | b'N' => {
                        if input.at_last() {
                            // no more input: the script ends; n has printed, N prints the space as it is
                            self.quit = true;
                            finished = Some(false);
                        } else {
                            if *letter == b'n' {
                                if !self.quiet {
                                    let end = self.pattern.len();
                                    self.print(run, out, end);
                                }
                                self.pattern.clear();
                            }
                            out.put(run, &core::mem::take(&mut self.appended));
                            if let Some((line, newline)) = input.next(run) {
                                if *letter == b'N' {
                                    self.pattern.push(b'\n');
                                }
                                self.pattern.extend_from_slice(&line);
                                self.newline = newline;
                                self.number += 1;
                            }
                        }
                    }
                    _ => {}
                },
            }
            self.script.commands[i].action = action;
            if self.pattern.len() > MAX_SPACE || self.hold.len() > MAX_SPACE {
                run.warn("line too long");
                self.status = 1;
                self.quit = true;
            }
            if let Some(deleted) = finished {
                return deleted;
            }
            i = next;
        }
        false
    }

    fn run(&mut self, run: &mut Run, input: &mut Input, out: &mut Output) {
        while !self.quit && !run.write_failed {
            let Some((line, newline)) = input.next(run) else { break };
            self.pattern = line;
            self.newline = newline;
            self.number += 1;
            self.substituted = false;
            let deleted = self.cycle(run, input, out);
            if !deleted && !self.quiet {
                // a line without an end gets one when more is to follow
                self.newline |= !self.appended.is_empty();
                let end = self.pattern.len();
                self.print(run, out, end);
            }
            out.put(run, &core::mem::take(&mut self.appended));
        }
    }
}

const USAGE: &str = "usage: sed [-nEs] [-i[suffix]] [-e script] [-f file] [script] [file...]";

pub fn sed(run: &mut Run, args: &[String]) -> i32 {
    let (mut quiet, mut separate, mut in_place) = (false, false, None::<String>);
    let mut syntax = Syntax::default();
    let mut scripts: Vec<String> = Vec::new();
    let mut operands: Vec<String> = Vec::new();
    let mut explicit = false;
    let mut i = 0;
    while i < args.len() {
        let a = &args[i];
        i += 1;
        if a == "--" {
            operands.extend_from_slice(&args[i..]);
            break;
        }
        if a.len() < 2 || !a.starts_with('-') {
            operands.push(a.clone());
            continue;
        }
        let mut chars = a[1..].chars();
        while let Some(c) = chars.next() {
            match c {
                'n' => quiet = true,
                'E' | 'r' => syntax.extended = true,
                's' => separate = true,
                'i' => {
                    in_place = Some(chars.as_str().to_string());
                    break;
                }
                'e' | 'f' => {
                    let rest = chars.as_str().to_string();
                    let value = if rest.is_empty() {
                        i += 1;
                        let Some(v) = args.get(i - 1) else {
                            run.warn(USAGE);
                            return 1;
                        };
                        v.clone()
                    } else {
                        rest
                    };
                    explicit = true;
                    if c == 'e' {
                        scripts.push(value);
                    } else {
                        match run.read_all(&value) {
                            Ok(text) => scripts.push(String::from_utf8_lossy(&text).trim_end_matches('\n').to_string()),
                            Err(e) => {
                                run.warn(&format!("{value}: {}", e.0));
                                return 1;
                            }
                        }
                    }
                    break;
                }
                other => {
                    run.warn(&format!("unknown option -{other}"));
                    return 1;
                }
            }
        }
    }
    if !explicit {
        if operands.is_empty() {
            run.warn(USAGE);
            return 1;
        }
        scripts.push(operands.remove(0));
    }
    let text = scripts.join("\n");
    let parser = Parser { text: text.as_bytes(), at: 0, syntax, script: Script { commands: Vec::new(), regexes: Vec::new() } };
    let mut script = match parser.parse() {
        Ok(s) => s,
        Err(e) => {
            run.warn(&e);
            return 1;
        }
    };
    if operands.is_empty() {
        if in_place.is_some() {
            run.warn("no input files");
            return 1;
        }
        operands.push("-".into());
    }
    let Some(suffix) = in_place else {
        let mut machine = Machine::new(&mut script, quiet);
        let mut status = 0;
        // -s: each file has its own line numbers and last line
        let groups: Vec<Vec<String>> = if separate { operands.into_iter().map(|f| alloc::vec![f]).collect() } else { alloc::vec![operands] };
        for files in groups {
            let mut input = Input::start(run, files);
            machine.number = 0;
            machine.run(run, &mut input, &mut Output::Standard);
            status |= i32::from(input.failed) * 2;
            if machine.quit {
                break;
            }
        }
        return if machine.status != 0 { machine.status } else { status };
    };
    let mut status = 0;
    for file in operands {
        match run.sys.stat(&file) {
            // rewriting a link would turn it into a copy of what it leads to
            Ok(Some(m)) if m.is_link => {
                run.warn(&format!("couldn't edit {file}: is a symbolic link"));
                status = 4;
            }
            Ok(Some(m)) if !m.is_dir => {
                for command in &mut script.commands {
                    command.active = None;
                }
                let mut machine = Machine::new(&mut script, quiet);
                let mut input = Input::start(run, alloc::vec![file.clone()]);
                let mut out = Output::File(Vec::new());
                machine.run(run, &mut input, &mut out);
                let Output::File(data) = out else { continue };
                if input.failed || machine.status != 0 {
                    status = machine.status.max(2);
                    continue;
                }
                if let Err(e) = replace(run, &file, &data, &suffix, m.mode) {
                    run.warn(&format!("{file}: {}", e.0));
                    status = 4;
                }
            }
            _ => {
                run.warn(&format!("can't read {file}: no such file"));
                status = 2;
            }
        }
    }
    status
}

/// The new contents take the file's place as a whole; with a suffix the old file is kept under it.
fn replace(run: &mut Run, path: &str, data: &[u8], suffix: &str, mode: u16) -> crate::Result<()> {
    let temporary = format!("{path}.sed-{}", run.sys.own_pid());
    // made anew, so that nothing is written through a link put at this name
    let _ = run.sys.remove(&temporary);
    let written = run
        .sys
        .create_private(&temporary)
        .and_then(|()| run.sys.create(&temporary))
        .and_then(|mut f| f.write_all(data))
        .and_then(|()| run.sys.set_mode(&temporary, mode & 0o777))
        .and_then(|()| if suffix.is_empty() { Ok(()) } else { run.sys.rename(path, &format!("{path}{suffix}")) })
        .and_then(|()| run.sys.rename(&temporary, path));
    if written.is_err() {
        let _ = run.sys.remove(&temporary);
    }
    written
}
