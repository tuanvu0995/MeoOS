//! less and more: a screenful at a time. The text comes from files or the input, the keys from the terminal
//! behind the command; where there is none (the output is piped or redirected) the text is copied through.

use crate::{args, Run, Terminal};
use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use posixre::{Regex, Syntax};

/// The screen rows of the text: lines cut at the width, tabs spread, control characters made visible.
fn rows(data: &[u8], width: usize) -> Vec<String> {
    let mut out = Vec::new();
    for line in crate::diff::lines(data) {
        let line = line.strip_suffix(b"\n").unwrap_or(line);
        let line = line.strip_suffix(b"\r").unwrap_or(line);
        let (mut row, mut used, mut at) = (String::new(), 0, 0);
        while let Some((code, n)) = posixre::char_at(line, at) {
            at += n;
            let shown: String = match char::from_u32(code) {
                Some('\t') => " ".repeat(8 - used % 8),
                Some(c) if (c as u32) < 32 => format!("^{}", (b'@' + c as u8) as char),
                Some(c) if c == '\x7f' => "^?".into(),
                Some(c) if (0x80..0xa0).contains(&(c as u32)) => ".".into(),
                Some(c) => c.into(),
                None => ".".into(), // a byte that is not UTF-8
            };
            let columns: usize = shown.chars().map(columns).sum();
            if used + columns > width && used > 0 {
                out.push(core::mem::take(&mut row));
                used = 0;
            }
            row += &shown;
            used += columns;
        }
        out.push(row);
    }
    out
}

/// Columns of a character: 2 for the East Asian wide ones and emoji, 0 for combining marks.
fn columns(c: char) -> usize {
    match c as u32 {
        0x0300..=0x036f | 0x20d0..=0x20ff | 0xfe20..=0xfe2f => 0,
        0x1100..=0x115f | 0x2e80..=0xa4cf | 0xac00..=0xd7a3 | 0xf900..=0xfaff | 0xfe30..=0xfe6f | 0xff00..=0xff60
        | 0xffe0..=0xffe6 | 0x1f300..=0x1f64f | 0x1f900..=0x1f9ff | 0x20000..=0x3fffd => 2,
        _ => 1,
    }
}

struct Pager<'a> {
    rows: &'a [String],
    height: usize,
    top: usize,
}

impl Pager<'_> {
    fn last_top(&self) -> usize {
        self.rows.len().saturating_sub(self.height)
    }

    fn draw(&self, run: &mut Run, status: &str) {
        run.print(b"\x1b[H\x1b[2J");
        for i in 0..self.height {
            match self.rows.get(self.top + i) {
                Some(row) => run.print(row.as_bytes()),
                None => run.print(b"~"),
            }
            run.print(b"\r\n");
        }
        run.print(format!("\x1b[7m{status}\x1b[0m").as_bytes());
        run.flush();
    }
}

/// `less [file...]` and `more [file...]`
pub fn pager(run: &mut Run, args: &[String], more: bool) -> i32 {
    let options = match args::parse(args, "NSRFXc", "") {
        Ok(o) => o,
        Err(e) => {
            run.warn(&e);
            return 2;
        }
    };
    let mut files = options.operands.clone();
    if files.is_empty() {
        files.push("-".into());
    }
    let mut data = Vec::new();
    let mut status = 0;
    for file in &files {
        match run.read_all(file) {
            Ok(d) => data.extend_from_slice(&d),
            Err(e) => {
                run.warn(&format!("{file}: {}", e.0));
                status = 1;
            }
        }
    }
    let Some(mut terminal) = run.sys.terminal() else {
        run.print(&data);
        return status;
    };
    if data.is_empty() {
        return status;
    }
    let (height, width) = terminal.size();
    let rows = rows(&data, width.max(20));
    let mut view = Pager { rows: &rows, height: height.max(3) - 1, top: 0 };
    // more, and less -F, do not stop at a text that fits
    if rows.len() <= view.height && (more || options.has('F')) {
        run.print(&data);
        return status;
    }
    interact(run, &mut terminal, &mut view, more);
    status
}

fn key(terminal: &mut Box<dyn Terminal>) -> Option<u8> {
    terminal.read_key()
}

fn interact(run: &mut Run, terminal: &mut Box<dyn Terminal>, view: &mut Pager, more: bool) {
    let mut search: Option<Regex> = None;
    let mut message = String::new();
    loop {
        if more && view.top >= view.last_top() {
            view.draw(run, "");
            run.print(b"\r\x1b[K");
            return;
        }
        let status = if !message.is_empty() {
            core::mem::take(&mut message)
        } else if more {
            format!("--More--({}%)", (view.top + view.height) * 100 / view.rows.len())
        } else if view.top >= view.last_top() {
            "(END)".into()
        } else {
            ":".into()
        };
        view.draw(run, &status);
        let page = view.height;
        let Some(first) = key(terminal) else { break };
        // the arrows and page keys: ESC [ A, ESC [ B, ESC [ 5 ~, ESC [ 6 ~
        let pressed = if first == 0x1b {
            match (key(terminal), key(terminal)) {
                (Some(b'['), Some(b'A')) => b'k',
                (Some(b'['), Some(b'B')) => b'j',
                (Some(b'['), Some(n @ (b'5' | b'6'))) => {
                    key(terminal);
                    if n == b'5' {
                        b'b'
                    } else {
                        b' '
                    }
                }
                _ => 0,
            }
        } else {
            first
        };
        match pressed {
            b'q' | b'Q' | 3 => break,
            b' ' | b'f' => view.top = (view.top + page).min(view.last_top()),
            b'\r' | b'\n' | b'j' | b'e' => view.top = (view.top + 1).min(view.last_top()),
            b'b' => view.top = view.top.saturating_sub(page),
            b'k' | b'y' => view.top = view.top.saturating_sub(1),
            b'd' => view.top = (view.top + page / 2).min(view.last_top()),
            b'u' => view.top = view.top.saturating_sub(page / 2),
            b'g' => view.top = 0,
            b'G' => view.top = view.last_top(),
            b'/' | b'n' => {
                if pressed == b'/' {
                    let typed = read_pattern(run, terminal);
                    search = match Regex::new(&typed, Syntax::default()) {
                        Ok(r) if !typed.is_empty() => Some(r),
                        _ => search.take(),
                    };
                }
                let from = view.top + usize::from(pressed == b'n');
                let found = search
                    .as_ref()
                    .and_then(|r| (from..view.rows.len()).find(|&i| r.is_match(view.rows[i].as_bytes())));
                match found {
                    Some(i) => view.top = i,
                    None => message = "Pattern not found".into(),
                }
            }
            _ => {}
        }
    }
    run.print(b"\r\x1b[K");
}

/// The text typed after `/`, up to Enter.
fn read_pattern(run: &mut Run, terminal: &mut Box<dyn Terminal>) -> String {
    run.print(b"\r\x1b[K/");
    run.flush();
    let mut typed = Vec::new();
    while let Some(k) = key(terminal) {
        match k {
            b'\r' | b'\n' => break,
            0x1b => return String::new(),
            0x7f | 0x08 => {
                if typed.pop().is_some() {
                    while typed.last().is_some_and(|&b| b & 0xc0 == 0x80) {
                        typed.pop();
                    }
                    run.print(b"\x08 \x08");
                }
            }
            k if k >= 0x20 && typed.len() < 256 => {
                typed.push(k);
                run.print(&[k]);
            }
            _ => {}
        }
        run.flush();
    }
    String::from_utf8_lossy(&typed).into_owned()
}
