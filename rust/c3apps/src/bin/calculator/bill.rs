//! The bill: committed lines, the running total, the line being typed, undo, and the text that Copy, Copy total
//! and Export CSV make. No screen and no system calls: tested on the host. docs/apps/calculator.md.

use crate::dec::{Dec, MathError};
use crate::expr;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

/// What a line does to the total.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Op {
    Add,
    Sub,
    Mul,
    Div,
}

impl Op {
    pub fn from_char(c: char) -> Option<Op> {
        match c {
            '+' => Some(Op::Add),
            '-' => Some(Op::Sub),
            '*' => Some(Op::Mul),
            '/' => Some(Op::Div),
            _ => None,
        }
    }

    pub fn symbol(self) -> &'static str {
        match self {
            Op::Add => "+",
            Op::Sub => "-",
            Op::Mul => "*",
            Op::Div => "/",
        }
    }

    /// `total` with a line of `value` applied.
    pub fn apply(self, total: Dec, value: Dec) -> Result<Dec, MathError> {
        match self {
            Op::Add => total.add(value),
            Op::Sub => total.sub(value),
            Op::Mul => total.mul(value),
            Op::Div => total.div(value),
        }
    }
}

#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Line {
    pub op: Op,
    pub expr: String,
    pub value: Dec,
}

/// What Undo goes back to.
#[derive(Clone)]
struct Snapshot {
    lines: Vec<Line>,
    total: Dec,
    typing: String,
    caret: usize,
    op: Op,
}

/// Undo steps kept.
const UNDO_DEPTH: usize = 64;
/// Characters in the typed line, at most.
pub const MAX_TYPING: usize = 200;

pub struct Bill {
    pub lines: Vec<Line>,
    pub total: Dec,
    /// The line being typed and the caret in it, a byte index (the line holds ASCII only).
    pub typing: String,
    pub caret: usize,
    /// The operator of the typed line.
    pub op: Op,
    /// Why the typed line could not be added at the last Enter; cleared by the next change to it.
    pub error: Option<String>,
    undo: Vec<Snapshot>,
    redo: Vec<Snapshot>,
}

impl Default for Bill {
    fn default() -> Bill {
        Bill::new()
    }
}

impl Bill {
    pub fn new() -> Bill {
        Bill { lines: Vec::new(), total: Dec::ZERO, typing: String::new(), caret: 0, op: Op::Add, error: None, undo: Vec::new(), redo: Vec::new() }
    }

    fn snapshot(&self) -> Snapshot {
        Snapshot { lines: self.lines.clone(), total: self.total, typing: self.typing.clone(), caret: self.caret, op: self.op }
    }

    fn restore(&mut self, s: Snapshot) {
        (self.lines, self.total, self.typing, self.caret, self.op) = (s.lines, s.total, s.typing, s.caret, s.op);
        self.error = None;
    }

    /// Keep the present state for Undo, before a change to the bill.
    fn remember(&mut self) {
        if self.undo.len() == UNDO_DEPTH {
            self.undo.remove(0);
        }
        self.undo.push(self.snapshot());
        self.redo.clear();
    }

    pub fn can_undo(&self) -> bool {
        !self.undo.is_empty()
    }

    pub fn can_redo(&self) -> bool {
        !self.redo.is_empty()
    }

    pub fn undo(&mut self) -> bool {
        let Some(s) = self.undo.pop() else { return false };
        self.redo.push(self.snapshot());
        self.restore(s);
        true
    }

    pub fn redo(&mut self) -> bool {
        let Some(s) = self.redo.pop() else { return false };
        self.undo.push(self.snapshot());
        self.restore(s);
        true
    }

    /// A typed character. On an empty line + - * / choose its operator; otherwise it goes in at the caret.
    /// False if it was not taken.
    pub fn type_char(&mut self, c: char) -> bool {
        if self.typing.is_empty() {
            if let Some(op) = Op::from_char(c) {
                self.op = op;
                self.error = None;
                return true;
            }
        }
        if !expr::allowed(c) || self.typing.len() >= MAX_TYPING {
            return false;
        }
        self.typing.insert(self.caret, c);
        self.caret += 1;
        self.error = None;
        true
    }

    /// Backspace: the character before the caret; on an empty line the operator goes back to +.
    pub fn backspace(&mut self) -> bool {
        if self.typing.is_empty() {
            let changed = self.op != Op::Add || self.error.is_some();
            self.op = Op::Add;
            self.error = None;
            return changed;
        }
        if self.caret == 0 {
            return false;
        }
        self.caret -= 1;
        self.typing.remove(self.caret);
        self.error = None;
        true
    }

    /// Delete: the character after the caret.
    pub fn delete(&mut self) -> bool {
        if self.caret >= self.typing.len() {
            return false;
        }
        self.typing.remove(self.caret);
        self.error = None;
        true
    }

    /// Moves the caret: -1 left, 1 right, i32::MIN to the start, i32::MAX to the end.
    pub fn move_caret(&mut self, by: i32) -> bool {
        let to = match by {
            i32::MIN => 0,
            i32::MAX => self.typing.len(),
            _ => (self.caret as i64 + i64::from(by)).clamp(0, self.typing.len() as i64) as usize,
        };
        let moved = to != self.caret;
        self.caret = to;
        moved
    }

    /// The value of the typed line, when it can be read; nothing for an empty line.
    pub fn live(&self) -> Option<Dec> {
        if self.typing.trim().is_empty() {
            return None;
        }
        expr::eval(&self.typing).ok()
    }

    /// Enter: adds the typed line to the bill, or keeps it with the reason it cannot be added.
    pub fn commit(&mut self) -> bool {
        if self.typing.trim().is_empty() {
            return false;
        }
        let result = expr::eval(&self.typing).and_then(|v| Ok((v, self.op.apply(self.total, v)?)));
        match result {
            Ok((value, total)) => {
                self.remember();
                let text = self.typing.trim().to_string();
                self.lines.push(Line { op: self.op, expr: text, value });
                self.total = total;
                self.typing.clear();
                self.caret = 0;
                self.op = Op::Add;
                self.error = None;
            }
            Err(e) => self.error = Some(e.message()),
        }
        true
    }

    /// Esc: every line and the typed one go at once; Undo brings them back.
    pub fn clear_all(&mut self) -> bool {
        if self.lines.is_empty() && self.typing.is_empty() && self.op == Op::Add {
            return false;
        }
        self.remember();
        self.lines.clear();
        self.total = Dec::ZERO;
        self.typing.clear();
        self.caret = 0;
        self.op = Op::Add;
        self.error = None;
        true
    }

    /// Paste: the first line of `text`, at the caret, without the characters a line cannot hold. On an empty
    /// line a leading + - * / chooses the operator, as when typed. A number with thousands separators, as Copy
    /// total gives it, comes without them.
    pub fn paste(&mut self, text: &str) -> bool {
        let first = text.split(['\n', '\r']).find(|l| !l.trim().is_empty()).unwrap_or("").trim();
        let plain;
        let first = if grouped(first) {
            plain = first.replace(',', "");
            plain.as_str()
        } else {
            first
        };
        let mut chars = first.chars().filter(|&c| expr::allowed(c)).peekable();
        if chars.peek().is_none() {
            return false;
        }
        self.remember();
        if self.typing.is_empty() {
            if let Some(op) = chars.peek().and_then(|&c| Op::from_char(c)) {
                self.op = op;
                chars.next();
            }
        }
        for c in chars {
            if self.typing.len() >= MAX_TYPING {
                break;
            }
            self.typing.insert(self.caret, c);
            self.caret += 1;
        }
        self.error = None;
        true
    }

    /// The text of Copy: the committed lines in columns, a rule and the total.
    pub fn copy_text(&self) -> String {
        let w = self.lines.iter().map(|l| l.expr.len()).max().unwrap_or(0).max(8);
        let total = self.total.money();
        let n = self.lines.iter().map(|l| l.value.money().len()).chain([total.len()]).max().unwrap_or(0);
        let mut out = String::new();
        for l in &self.lines {
            out += &format!("{} {:<w$}  {:>n$}\n", l.op.symbol(), l.expr, l.value.money(), w = w, n = n);
        }
        out += &"-".repeat(w + n + 4);
        out += &format!("\n  {:<w$}  {:>n$}", "Total", total, w = w, n = n);
        out
    }

    /// The text of Copy total: the total as shown.
    pub fn total_text(&self) -> String {
        self.total.money()
    }

    /// The file of Export CSV, as dcalc writes it: name (the line number), op, calc (the expression) and
    /// value, then a row with the total.
    pub fn csv(&self) -> String {
        let mut out = String::from("name,op,calc,value\n");
        for (i, l) in self.lines.iter().enumerate() {
            let row = [(i + 1).to_string(), l.op.symbol().to_string(), l.expr.clone(), l.value.plain()];
            out += &csv_row(&row);
        }
        out += &csv_row(&[String::new(), String::new(), String::from("Total = "), self.total.plain()]);
        out
    }
}

/// Is `s` one number written with thousands separators, as `Dec::money` writes it: "1,250,000.00", "-1,000"?
fn grouped(s: &str) -> bool {
    let s = s.strip_prefix(['-', '+']).unwrap_or(s);
    let (int, frac) = s.split_once('.').unwrap_or((s, ""));
    let mut groups = int.split(',');
    let head = groups.next().unwrap_or("");
    let digits = |g: &str| g.bytes().all(|b| b.is_ascii_digit());
    int.contains(',')
        && (1..=3).contains(&head.len())
        && digits(head)
        && groups.all(|g| g.len() == 3 && digits(g))
        && digits(frac)
}

/// One record, quoted as Go's encoding/csv does: a field with a comma, a quote, a line break or a leading space
/// goes in quotes, its quotes doubled.
fn csv_row(fields: &[String]) -> String {
    let mut out = String::new();
    for (i, f) in fields.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        if f.contains([',', '"', '\n', '\r']) || f.starts_with(' ') {
            out.push('"');
            out += &f.replace('"', "\"\"");
            out.push('"');
        } else {
            out += f;
        }
    }
    out.push('\n');
    out
}
