//! Pattern text to a tree. Both syntaxes share the tree; they differ in which characters are special.

use crate::Syntax;
use alloc::boxed::Box;
use alloc::vec::Vec;

/// Deepest nesting of groups.
const MAX_DEPTH: usize = 40;
/// Largest number in `{m,n}` (RE_DUP_MAX).
const MAX_REPEAT: u32 = 255;

/// Why a pattern was refused.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    Brackets,
    Parentheses,
    Braces,
    Repeat,
    Trailing,
    Range,
    Class,
    BackReference,
    TooBig,
}

impl Error {
    pub fn message(self) -> &'static str {
        match self {
            Error::Brackets => "unmatched [",
            Error::Parentheses => "unmatched ( or )",
            Error::Braces => "bad { }",
            Error::Repeat => "nothing to repeat",
            Error::Trailing => "trailing backslash",
            Error::Range => "bad range in [ ]",
            Error::Class => "unknown character class",
            Error::BackReference => "back-references are not supported",
            Error::TooBig => "pattern too large",
        }
    }
}

/// The classes that have a name.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Named {
    Alnum,
    Alpha,
    Blank,
    Cntrl,
    Digit,
    Graph,
    Lower,
    Print,
    Punct,
    Space,
    Upper,
    Word,
    Xdigit,
}

impl Named {
    pub fn contains(self, c: u32) -> bool {
        let Some(c) = char::from_u32(c) else { return false };
        match self {
            Named::Alnum => c.is_alphanumeric(),
            Named::Alpha => c.is_alphabetic(),
            Named::Blank => c == ' ' || c == '\t',
            Named::Cntrl => c.is_control(),
            Named::Digit => c.is_ascii_digit(),
            Named::Graph => !c.is_control() && !c.is_whitespace(),
            Named::Lower => c.is_lowercase(),
            Named::Print => !c.is_control(),
            Named::Punct => c.is_ascii_punctuation(),
            Named::Space => c.is_whitespace(),
            Named::Upper => c.is_uppercase(),
            Named::Word => c.is_alphanumeric() || c == '_',
            Named::Xdigit => c.is_ascii_hexdigit(),
        }
    }
}

/// A `[...]` set, or a shorthand such as `\w`.
#[derive(Debug, Default)]
pub struct Class {
    pub negated: bool,
    pub ranges: Vec<(u32, u32)>,
    pub named: Vec<Named>,
}

impl Class {
    pub fn contains(&self, c: u32) -> bool {
        self.ranges.iter().any(|&(a, b)| a <= c && c <= b) || self.named.iter().any(|n| n.contains(c))
    }
}

/// A position that matches nothing but must hold.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Assert {
    LineStart,
    LineEnd,
    WordBoundary,
    NotWordBoundary,
    WordStart,
    WordEnd,
}

#[derive(Debug)]
pub enum Node {
    Empty,
    Char(u32),
    Any,
    Class(Class),
    Assert(Assert),
    Group(usize, Box<Node>),
    Concat(Vec<Node>),
    Alternate(Vec<Node>),
    Repeat(Box<Node>, u32, Option<u32>),
}

struct Parser<'a> {
    text: &'a [u8],
    at: usize,
    extended: bool,
    groups: usize,
    depth: usize,
}

pub fn parse(pattern: &str, syntax: Syntax) -> Result<Node, Error> {
    let mut p = Parser { text: pattern.as_bytes(), at: 0, extended: syntax.extended, groups: 0, depth: 0 };
    let node = p.alternation()?;
    if p.at < p.text.len() {
        return Err(Error::Parentheses);
    }
    Ok(node)
}

impl Parser<'_> {
    fn peek(&self, ahead: usize) -> Option<u8> {
        self.text.get(self.at + ahead).copied()
    }

    /// Consumes the operator `op`, which is written with a backslash in the basic syntax and without in the
    /// extended one (the other way round for none of them).
    fn operator(&mut self, op: u8) -> bool {
        if self.extended && self.peek(0) == Some(op) {
            self.at += 1;
            true
        } else if !self.extended && self.peek(0) == Some(b'\\') && self.peek(1) == Some(op) {
            self.at += 2;
            true
        } else {
            false
        }
    }

    fn at_operator(&mut self, op: u8) -> bool {
        let start = self.at;
        let found = self.operator(op);
        self.at = start;
        found
    }

    fn alternation(&mut self) -> Result<Node, Error> {
        let mut branches = Vec::new();
        branches.push(self.concatenation()?);
        while self.operator(b'|') {
            branches.push(self.concatenation()?);
        }
        Ok(if branches.len() == 1 { branches.pop().unwrap_or(Node::Empty) } else { Node::Alternate(branches) })
    }

    fn concatenation(&mut self) -> Result<Node, Error> {
        let mut items: Vec<Node> = Vec::new();
        while self.at < self.text.len() && !self.at_operator(b'|') && !(self.depth > 0 && self.at_operator(b')')) {
            // in the basic syntax `^` is an anchor only in front, and `*` in front is an ordinary character
            let first = items.is_empty() || matches!(items.last(), Some(Node::Assert(Assert::LineStart)));
            let atom = self.atom(items.is_empty(), first)?;
            let repeated = if matches!(atom, Node::Assert(_)) { atom } else { self.repetition(atom)? };
            items.push(repeated);
        }
        Ok(match items.len() {
            0 => Node::Empty,
            1 => items.pop().unwrap_or(Node::Empty),
            _ => Node::Concat(items),
        })
    }

    fn repetition(&mut self, mut node: Node) -> Result<Node, Error> {
        let mut applied = 0;
        loop {
            let (min, max) = if self.peek(0) == Some(b'*') {
                self.at += 1;
                (0, None)
            } else if self.operator(b'+') {
                (1, None)
            } else if self.operator(b'?') {
                (0, Some(1))
            } else if self.operator(b'{') {
                self.bounds()?
            } else {
                return Ok(node);
            };
            applied += 1;
            if applied > 4 {
                return Err(Error::TooBig);
            }
            node = Node::Repeat(Box::new(node), min, max);
        }
    }

    fn number(&mut self) -> Result<Option<u32>, Error> {
        let mut n: Option<u32> = None;
        while let Some(d @ b'0'..=b'9') = self.peek(0) {
            let next = n.unwrap_or(0) * 10 + u32::from(d - b'0');
            if next > MAX_REPEAT {
                return Err(Error::Braces);
            }
            n = Some(next);
            self.at += 1;
        }
        Ok(n)
    }

    fn bounds(&mut self) -> Result<(u32, Option<u32>), Error> {
        let min = self.number()?;
        let max = if self.peek(0) == Some(b',') {
            self.at += 1;
            self.number()?
        } else {
            Some(min.ok_or(Error::Braces)?)
        };
        let min = min.unwrap_or(0);
        if !self.operator(b'}') || max.is_some_and(|max| max < min) {
            return Err(Error::Braces);
        }
        Ok((min, max))
    }

    fn next_char(&mut self) -> u32 {
        let (c, n) = crate::char_at(self.text, self.at).unwrap_or((0, 1));
        self.at += n;
        c
    }

    fn atom(&mut self, at_start: bool, star_is_literal: bool) -> Result<Node, Error> {
        if self.operator(b'(') {
            self.depth += 1;
            if self.depth > MAX_DEPTH {
                return Err(Error::TooBig);
            }
            self.groups += 1;
            let group = self.groups;
            let inner = self.alternation()?;
            if !self.operator(b')') {
                return Err(Error::Parentheses);
            }
            self.depth -= 1;
            return Ok(Node::Group(group, Box::new(inner)));
        }
        let c = self.next_char();
        Ok(match c as u8 {
            _ if c > 0x7f => Node::Char(c),
            b'.' => Node::Any,
            b'[' => Node::Class(self.class()?),
            b'^' if self.extended || at_start => Node::Assert(Assert::LineStart),
            b'$' if self.extended || self.at == self.text.len() || self.at_operator(b')') || self.at_operator(b'|') => {
                Node::Assert(Assert::LineEnd)
            }
            b'\\' => self.escape()?,
            b'*' if !self.extended && star_is_literal => Node::Char(c),
            b'*' => return Err(Error::Repeat),
            b'+' | b'?' | b'{' if self.extended => return Err(Error::Repeat),
            b')' if self.extended => return Err(Error::Parentheses),
            _ => Node::Char(c),
        })
    }

    fn escape(&mut self) -> Result<Node, Error> {
        if self.at >= self.text.len() {
            return Err(Error::Trailing);
        }
        let c = self.next_char();
        let shorthand = |named, negated| Node::Class(Class { negated, ranges: Vec::new(), named: alloc::vec![named] });
        Ok(match c as u8 {
            _ if c > 0x7f => Node::Char(c),
            b'1'..=b'9' => return Err(Error::BackReference),
            b'w' => shorthand(Named::Word, false),
            b'W' => shorthand(Named::Word, true),
            b's' => shorthand(Named::Space, false),
            b'S' => shorthand(Named::Space, true),
            b'd' => shorthand(Named::Digit, false),
            b'b' => Node::Assert(Assert::WordBoundary),
            b'B' => Node::Assert(Assert::NotWordBoundary),
            b'<' => Node::Assert(Assert::WordStart),
            b'>' => Node::Assert(Assert::WordEnd),
            b'n' => Node::Char(u32::from(b'\n')),
            b't' => Node::Char(u32::from(b'\t')),
            b'r' => Node::Char(u32::from(b'\r')),
            // a repetition operator of the basic syntax with nothing in front of it
            b'+' | b'?' | b'{' if !self.extended => return Err(Error::Repeat),
            _ => Node::Char(c),
        })
    }

    /// The character of a set, with the few escapes scripts write there.
    fn class_char(&mut self) -> Result<u32, Error> {
        if self.peek(0) == Some(b'[') && matches!(self.peek(1), Some(b'.' | b'=')) {
            let kind = self.peek(1);
            self.at += 2;
            let c = self.next_char();
            if self.peek(0) != kind || self.peek(1) != Some(b']') {
                return Err(Error::Brackets);
            }
            self.at += 2;
            return Ok(c);
        }
        let c = self.next_char();
        if c == u32::from(b'\\') {
            let escaped = match self.peek(0) {
                Some(b'n') => Some(b'\n'),
                Some(b't') => Some(b'\t'),
                Some(b'r') => Some(b'\r'),
                Some(b'\\') => Some(b'\\'),
                Some(b']') => None, // `\` is an ordinary character in a set
                _ => None,
            };
            if let Some(e) = escaped {
                self.at += 1;
                return Ok(u32::from(e));
            }
        }
        Ok(c)
    }

    fn class(&mut self) -> Result<Class, Error> {
        let mut class = Class::default();
        if self.peek(0) == Some(b'^') {
            self.at += 1;
            class.negated = true;
        }
        let mut first = true;
        loop {
            let Some(b) = self.peek(0) else { return Err(Error::Brackets) };
            if b == b']' && !first {
                self.at += 1;
                return Ok(class);
            }
            first = false;
            if b == b'[' && self.peek(1) == Some(b':') {
                let rest = &self.text[self.at + 2..];
                let end = rest.windows(2).position(|w| w == b":]").ok_or(Error::Brackets)?;
                class.named.push(match &rest[..end] {
                    b"alnum" => Named::Alnum,
                    b"alpha" => Named::Alpha,
                    b"blank" => Named::Blank,
                    b"cntrl" => Named::Cntrl,
                    b"digit" => Named::Digit,
                    b"graph" => Named::Graph,
                    b"lower" => Named::Lower,
                    b"print" => Named::Print,
                    b"punct" => Named::Punct,
                    b"space" => Named::Space,
                    b"upper" => Named::Upper,
                    b"xdigit" => Named::Xdigit,
                    _ => return Err(Error::Class),
                });
                self.at += end + 4;
                continue;
            }
            let low = self.class_char()?;
            if self.peek(0) == Some(b'-') && self.peek(1).is_some_and(|n| n != b']') {
                self.at += 1;
                let high = self.class_char()?;
                if high < low {
                    return Err(Error::Range);
                }
                class.ranges.push((low, high));
            } else {
                class.ranges.push((low, low));
            }
        }
    }
}
