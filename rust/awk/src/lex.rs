//! The words of an awk program. Whether `/` divides or starts a regular expression follows from the word before.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

#[derive(Clone, Debug, PartialEq)]
pub enum Tok {
    Num(f64),
    Str(Vec<u8>),
    Ere(String),
    Name(String),
    /// A name directly followed by `(`: a call of a function of the program.
    Call(String),
    /// A keyword or the name of a built-in function.
    Word(&'static str),
    Op(&'static str),
    Newline,
    End,
}

pub const BUILTINS: &[&str] = &[
    "length", "index", "substr", "split", "sub", "gsub", "match", "sprintf", "sin", "cos", "atan2", "exp", "log",
    "sqrt", "int", "rand", "srand", "tolower", "toupper", "close", "fflush", "system",
];

const KEYWORDS: &[&str] = &[
    "BEGIN", "END", "if", "else", "while", "for", "do", "break", "continue", "next", "nextfile", "exit", "return",
    "delete", "print", "printf", "getline", "function", "func", "in",
];

/// Longest first.
const OPERATORS: &[&str] = &[
    "**=", "+=", "-=", "*=", "/=", "%=", "^=", "||", "&&", "==", "<=", ">=", "!=", "!~", "++", "--", ">>", "**",
    "{", "}", "(", ")", "[", "]", ",", ";", "+", "-", "*", "/", "%", "^", "!", ">", "<", "|", "?", ":", "~", "$",
    "=",
];

/// The escapes of a string: `\n \t \r \a \b \f \v \/ \" \\`, octal and `\x`; an unknown one stands as it is.
pub fn unescape(text: &[u8]) -> Vec<u8> {
    let mut out = Vec::new();
    let mut i = 0;
    while i < text.len() {
        let b = text[i];
        i += 1;
        if b != b'\\' || i >= text.len() {
            out.push(b);
            continue;
        }
        let c = text[i];
        i += 1;
        let byte = match c {
            b'n' => b'\n',
            b't' => b'\t',
            b'r' => b'\r',
            b'a' => 7,
            b'b' => 8,
            b'f' => 12,
            b'v' => 11,
            b'/' | b'"' | b'\\' => c,
            b'0'..=b'7' | b'x' => {
                let (radix, most) = if c == b'x' { (16, 2) } else { (8, 3) };
                let mut at = if c == b'x' { i } else { i - 1 };
                let (mut value, mut digits) = (0u32, 0);
                while digits < most {
                    let Some(d) = text.get(at).and_then(|&d| (d as char).to_digit(radix)) else { break };
                    value = value * radix + d;
                    at += 1;
                    digits += 1;
                }
                if digits == 0 {
                    out.push(b'\\');
                    c
                } else {
                    i = at;
                    value as u8
                }
            }
            other => {
                out.push(b'\\');
                other
            }
        };
        out.push(byte);
    }
    out
}

/// The words of `text`, each with its line number.
pub fn lex(text: &[u8]) -> Result<Vec<(Tok, u32)>, String> {
    let mut out: Vec<(Tok, u32)> = Vec::new();
    let mut at = 0;
    let mut line = 1;
    let fail = |line: u32, what: &str| Err(format!("line {line}: {what}"));
    while at < text.len() {
        let c = text[at];
        let next = text.get(at + 1).copied();
        match c {
            b' ' | b'\t' | b'\r' => at += 1,
            b'\\' if next == Some(b'\n') => {
                at += 2;
                line += 1;
            }
            b'#' => {
                while at < text.len() && text[at] != b'\n' {
                    at += 1;
                }
            }
            b'\n' => {
                out.push((Tok::Newline, line));
                line += 1;
                at += 1;
            }
            b'"' => {
                let start = at + 1;
                at = start;
                while at < text.len() && text[at] != b'"' && text[at] != b'\n' {
                    at += if text[at] == b'\\' { 2 } else { 1 };
                }
                if text.get(at) != Some(&b'"') {
                    return fail(line, "unterminated string");
                }
                out.push((Tok::Str(unescape(&text[start..at])), line));
                at += 1;
            }
            b'/' if !ends_value(out.last().map(|t| &t.0)) => {
                at += 1;
                let mut pattern = Vec::new();
                let mut in_set = false;
                loop {
                    match text.get(at) {
                        None | Some(b'\n') => return fail(line, "unterminated regular expression"),
                        Some(b'/') if !in_set => break,
                        Some(b'\\') => {
                            // only the escaped slash loses its backslash; the rest is for the expression
                            match text.get(at + 1) {
                                Some(b'/') => pattern.push(b'/'),
                                Some(&other) => pattern.extend_from_slice(&[b'\\', other]),
                                None => return fail(line, "unterminated regular expression"),
                            }
                            at += 2;
                            continue;
                        }
                        Some(&other) => {
                            if other == b'[' && !in_set {
                                in_set = true;
                                pattern.push(other);
                                at += 1;
                                // a `]` here belongs to the set
                                if text.get(at) == Some(&b'^') {
                                    pattern.push(b'^');
                                    at += 1;
                                }
                                if text.get(at) == Some(&b']') {
                                    pattern.push(b']');
                                    at += 1;
                                }
                                continue;
                            }
                            if other == b'[' && matches!(text.get(at + 1), Some(b':' | b'.' | b'=')) {
                                while at < text.len() && text[at] != b']' {
                                    pattern.push(text[at]);
                                    at += 1;
                                }
                                pattern.push(b']');
                                at += 1;
                                continue;
                            }
                            in_set &= other != b']';
                            pattern.push(other);
                            at += 1;
                        }
                    }
                }
                at += 1;
                let Ok(pattern) = String::from_utf8(pattern) else { return fail(line, "not text") };
                out.push((Tok::Ere(pattern), line));
            }
            b'0'..=b'9' | b'.' if c != b'.' || next.is_some_and(|d| d.is_ascii_digit()) => {
                let (value, length) = crate::value::number_prefix(&text[at..]);
                out.push((Tok::Num(value), line));
                at += length.max(1);
            }
            c if c.is_ascii_alphabetic() || c == b'_' => {
                let start = at;
                while at < text.len() && (text[at].is_ascii_alphanumeric() || text[at] == b'_') {
                    at += 1;
                }
                let name = core::str::from_utf8(&text[start..at]).unwrap_or("");
                let word = KEYWORDS.iter().chain(BUILTINS).find(|&&k| k == name);
                out.push((
                    match word {
                        Some(&w) => Tok::Word(w),
                        None if text.get(at) == Some(&b'(') => Tok::Call(name.into()),
                        None => Tok::Name(name.into()),
                    },
                    line,
                ));
            }
            _ => {
                let Some(&op) = OPERATORS.iter().find(|op| text[at..].starts_with(op.as_bytes())) else {
                    return fail(line, "unexpected character");
                };
                at += op.len();
                out.push((
                    Tok::Op(match op {
                        "**" => "^",
                        "**=" => "^=",
                        op => op,
                    }),
                    line,
                ));
            }
        }
    }
    out.push((Tok::Newline, line));
    out.push((Tok::End, line));
    Ok(out)
}

/// After these a `/` divides.
fn ends_value(last: Option<&Tok>) -> bool {
    match last {
        Some(Tok::Num(_) | Tok::Str(_) | Tok::Name(_) | Tok::Ere(_)) => true,
        Some(Tok::Op(op)) => matches!(*op, ")" | "]" | "++" | "--" | "$"),
        Some(Tok::Word(w)) => *w == "length",
        _ => false,
    }
}
