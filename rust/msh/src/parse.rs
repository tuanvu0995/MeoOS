//! Shell syntax. Operators are retained in a list of pipelines and ordered redirections.
use alloc::string::{String, ToString};
use alloc::vec::Vec;

/// A redirection's destination stream and operation.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum RedirectKind {
    Input,
    Output,
    Append,
    Error,
    ErrorAppend,
    ErrorToOutput,
    OutputToError,
}

/// One redirection after its target has been expanded.
#[derive(Clone, Debug, PartialEq)]
pub struct Redirect {
    pub kind: RedirectKind,
    pub target: String,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) enum When {
    Always,
    Success,
    Failure,
}

#[derive(Debug)]
pub(crate) struct Item {
    pub when: When,
    pub commands: Vec<Command>,
}

#[derive(Debug)]
pub(crate) struct Command {
    pub words: Vec<String>,
    pub redirects: Vec<(RedirectKind, Option<String>)>,
}

// Keep quotes and escapes in words for the expansion pass.
#[derive(Debug, PartialEq)]
enum Token {
    Word(String),
    Pipe,
    And,
    Or,
    Sep,
    Newline,
    Redir(RedirectKind),
}

fn tokens(s: &str) -> Result<Vec<Token>, String> {
    let b = s.as_bytes();
    let mut out = Vec::new();
    let mut i = 0;
    while i < b.len() {
        if b[i] == b'\\' && b.get(i + 1) == Some(&b'\n') {
            i += 2;
            continue;
        }
        if matches!(b[i], b' ' | b'\t' | b'\r') {
            i += 1;
            continue;
        }
        if b[i] == b'#' {
            while i < b.len() && b[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        let rest = &s[i..];
        let op = [
            ("2>&1", Token::Redir(RedirectKind::ErrorToOutput)),
            (">&2", Token::Redir(RedirectKind::OutputToError)),
            ("1>>", Token::Redir(RedirectKind::Append)),
            ("1>", Token::Redir(RedirectKind::Output)),
            ("2>>", Token::Redir(RedirectKind::ErrorAppend)),
            ("2>", Token::Redir(RedirectKind::Error)),
            (">>", Token::Redir(RedirectKind::Append)),
            (">", Token::Redir(RedirectKind::Output)),
            ("<", Token::Redir(RedirectKind::Input)),
            ("&&", Token::And),
            ("||", Token::Or),
            ("|", Token::Pipe),
            (";", Token::Sep),
            ("\n", Token::Newline),
        ]
        .into_iter()
        .find(|(p, _)| rest.starts_with(p));
        if let Some((p, t)) = op {
            out.push(t);
            i += p.len();
            continue;
        }
        if b[i] == b'&' {
            return Err("unexpected &".into());
        }
        let start = i;
        let mut quote = 0;
        while i < b.len() {
            let c = b[i];
            if c == b'\\' && quote != b'\'' {
                if i + 1 >= b.len() {
                    return Err("unfinished escape".into());
                }
                i += 2;
                continue;
            }
            if c == b'$' && quote != b'\'' && b.get(i + 1) == Some(&b'(') {
                if b.get(i + 2) == Some(&b'(') {
                    return Err("arithmetic expansion is not supported".into());
                }
                let end = substitution_end(b, i + 2)?;
                parse(&s[i + 2..end])?;
                i = end + 1;
                continue;
            }
            if quote != 0 {
                if c == quote {
                    quote = 0;
                }
                i += 1;
                continue;
            }
            if c == b'\'' || c == b'"' {
                quote = c;
                i += 1;
                continue;
            }
            if matches!(c, b' ' | b'\t' | b'\r' | b'\n' | b';' | b'|' | b'&' | b'<' | b'>') {
                break;
            }
            i += 1;
        }
        if quote != 0 {
            return Err("unclosed quote".into());
        }
        if i == start {
            return Err("unexpected token".into());
        }
        out.push(Token::Word(s[start..i].to_string()));
    }
    Ok(out)
}

/// Find the matching parenthesis of a command substitution.
pub(crate) fn substitution_end(b: &[u8], mut i: usize) -> Result<usize, String> {
    let mut depth = 1usize;
    let mut quote = 0;
    while i < b.len() {
        match b[i] {
            b'\\' if quote != b'\'' => {
                i += 2;
                continue;
            }
            c if quote != 0 && c == quote => quote = 0,
            b'\'' | b'"' if quote == 0 => quote = b[i],
            b'$' if quote != b'\'' && b.get(i + 1) == Some(&b'(') => {
                depth += 1;
                i += 1;
            }
            b')' if quote == 0 => {
                depth -= 1;
                if depth == 0 {
                    return Ok(i);
                }
            }
            _ => {}
        }
        i += 1;
    }
    Err("unclosed command substitution".into())
}

pub(crate) fn parse(s: &str) -> Result<Vec<Item>, String> {
    let ts = tokens(s)?;
    let mut out = Vec::new();
    let mut i = 0;
    let mut when = When::Always;
    while i < ts.len() {
        if matches!(ts[i], Token::Sep | Token::Newline) {
            i += 1;
            continue;
        }
        let mut commands = Vec::new();
        loop {
            let mut cmd = Command {
                words: Vec::new(),
                redirects: Vec::new(),
            };
            while i < ts.len() {
                match &ts[i] {
                    Token::Word(w) => {
                        cmd.words.push(w.clone());
                        i += 1;
                    }
                    Token::Redir(k) => {
                        let k = *k;
                        i += 1;
                        if matches!(k, RedirectKind::ErrorToOutput | RedirectKind::OutputToError) {
                            cmd.redirects.push((k, None));
                        } else if let Some(Token::Word(w)) = ts.get(i) {
                            cmd.redirects.push((k, Some(w.clone())));
                            i += 1;
                        } else {
                            return Err("missing redirection target".into());
                        }
                    }
                    _ => break,
                }
            }
            if cmd.words.is_empty() {
                return Err("missing command".into());
            }
            commands.push(cmd);
            if ts.get(i) == Some(&Token::Pipe) {
                i += 1;
                while ts.get(i) == Some(&Token::Newline) {
                    i += 1;
                }
                continue;
            }
            break;
        }
        out.push(Item { when, commands });
        when = match ts.get(i) {
            Some(Token::And) => When::Success,
            Some(Token::Or) => When::Failure,
            Some(Token::Sep | Token::Newline) => When::Always,
            None => break,
            _ => return Err("unexpected token".into()),
        };
        i += 1;
        if when != When::Always {
            while ts.get(i) == Some(&Token::Newline) {
                i += 1;
            }
        }
        if i == ts.len() && when != When::Always {
            return Err("missing command".into());
        }
    }
    Ok(out)
}
