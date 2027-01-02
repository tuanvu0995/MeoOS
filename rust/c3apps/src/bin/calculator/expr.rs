//! The expression of one line: numbers, + - * /, brackets, a minus before a number or bracket, and the functions
//! abs, ceil, max, min, pow and sqrt. Evaluated exactly with `Dec`. docs/apps/calculator.md, "Lines".

use crate::dec::{Dec, MathError};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// Brackets and functions inside each other, at most: the parser recurses, and an app's stack is small.
const MAX_DEPTH: u32 = 32;

/// Why a line has no value.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Error {
    Math(MathError),
    /// A sentence that ends with a full stop.
    Syntax(String),
}

impl Error {
    pub fn message(&self) -> String {
        match self {
            Error::Math(e) => String::from(e.message()),
            Error::Syntax(s) => s.clone(),
        }
    }
}

impl From<MathError> for Error {
    fn from(e: MathError) -> Error {
        Error::Math(e)
    }
}

type Result = core::result::Result<Dec, Error>;

fn syntax(s: String) -> Error {
    Error::Syntax(s)
}

/// The characters a line can hold; others are not taken when typed or pasted.
pub fn allowed(c: char) -> bool {
    c.is_ascii_alphanumeric() || " .,+-*/()".contains(c)
}

/// The value of `s`, or why it has none.
pub fn eval(s: &str) -> Result {
    let mut p = Parser { s: s.as_bytes(), at: 0, depth: 0 };
    let v = p.sum()?;
    p.blank();
    match p.peek() {
        None => Ok(v),
        Some(b')') => Err(syntax(String::from("A bracket closes that was not opened."))),
        Some(c) => Err(unexpected(c)),
    }
}

fn unexpected(c: u8) -> Error {
    syntax(format!("Unexpected \"{}\".", c as char))
}

struct Parser<'a> {
    s: &'a [u8],
    at: usize,
    depth: u32,
}

impl Parser<'_> {
    fn blank(&mut self) {
        while self.s.get(self.at) == Some(&b' ') {
            self.at += 1;
        }
    }

    fn peek(&self) -> Option<u8> {
        self.s.get(self.at).copied()
    }

    /// Terms joined by + and -.
    fn sum(&mut self) -> Result {
        let mut v = self.product()?;
        loop {
            self.blank();
            match self.peek() {
                Some(b'+') => {
                    self.at += 1;
                    v = v.add(self.product()?)?;
                }
                Some(b'-') => {
                    self.at += 1;
                    v = v.sub(self.product()?)?;
                }
                _ => return Ok(v),
            }
        }
    }

    /// Factors joined by * and /.
    fn product(&mut self) -> Result {
        let mut v = self.factor()?;
        loop {
            self.blank();
            match self.peek() {
                Some(b'*') => {
                    self.at += 1;
                    v = v.mul(self.factor()?)?;
                }
                Some(b'/') => {
                    self.at += 1;
                    v = v.div(self.factor()?)?;
                }
                _ => return Ok(v),
            }
        }
    }

    /// A number, a bracket, a function, or one of them after a sign.
    fn factor(&mut self) -> Result {
        self.blank();
        let Some(c) = self.peek() else {
            return Err(syntax(String::from("The line ends too early.")));
        };
        match c {
            b'-' | b'+' => {
                self.at += 1;
                let v = self.deeper(|p| p.factor())?;
                Ok(if c == b'-' { v.neg() } else { v })
            }
            b'(' => {
                self.at += 1;
                let v = self.deeper(|p| p.sum())?;
                self.close()?;
                Ok(v)
            }
            b'0'..=b'9' | b'.' => {
                let start = self.at;
                while matches!(self.peek(), Some(b'0'..=b'9' | b'.')) {
                    self.at += 1;
                }
                let text = core::str::from_utf8(&self.s[start..self.at]).unwrap_or("");
                match Dec::parse(text) {
                    Some(v) => Ok(v?),
                    None => Err(syntax(format!("\"{}\" is not a number.", text))),
                }
            }
            b'a'..=b'z' | b'A'..=b'Z' => self.function(),
            _ => Err(unexpected(c)),
        }
    }

    fn deeper(&mut self, f: impl FnOnce(&mut Self) -> Result) -> Result {
        if self.depth >= MAX_DEPTH {
            return Err(syntax(String::from("Too many brackets inside each other.")));
        }
        self.depth += 1;
        let v = f(self);
        self.depth -= 1;
        v
    }

    fn close(&mut self) -> core::result::Result<(), Error> {
        self.blank();
        match self.peek() {
            Some(b')') => {
                self.at += 1;
                Ok(())
            }
            None => Err(syntax(String::from("A closing bracket is missing."))),
            Some(c) => Err(unexpected(c)),
        }
    }

    fn function(&mut self) -> Result {
        let start = self.at;
        while self.peek().is_some_and(|c| c.is_ascii_alphanumeric()) {
            self.at += 1;
        }
        let mut name = String::from(core::str::from_utf8(&self.s[start..self.at]).unwrap_or(""));
        name.make_ascii_lowercase();
        let arity = match name.as_str() {
            "abs" | "ceil" | "sqrt" => 1,
            "pow" => 2,
            "max" | "min" => 0,
            _ => {
                self.blank();
                return Err(syntax(if self.peek() == Some(b'(') {
                    format!("Unknown function: {}.", name)
                } else {
                    format!("Unknown name: {}.", name)
                }));
            }
        };
        self.blank();
        if self.peek() != Some(b'(') {
            return Err(syntax(format!("{} needs its numbers in brackets.", name)));
        }
        self.at += 1;
        let mut args = Vec::new();
        self.blank();
        if self.peek() != Some(b')') {
            loop {
                args.push(self.deeper(|p| p.sum())?);
                self.blank();
                if self.peek() == Some(b',') {
                    self.at += 1;
                } else {
                    break;
                }
            }
        }
        self.close()?;
        let fits = if arity == 0 { !args.is_empty() } else { args.len() == arity };
        if !fits {
            return Err(syntax(match arity {
                0 => format!("{} takes at least 1 number.", name),
                1 => format!("{} takes 1 number.", name),
                _ => format!("{} takes {} numbers.", name, arity),
            }));
        }
        Ok(match name.as_str() {
            "abs" => args[0].abs(),
            "ceil" => args[0].ceil()?,
            "sqrt" => args[0].sqrt()?,
            "pow" => args[0].pow(args[1])?,
            "max" => args.iter().copied().max().unwrap_or_default(),
            _ => args.iter().copied().min().unwrap_or_default(),
        })
    }
}
