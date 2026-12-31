//! `expr`: one expression, one argument per token. Status 0: the result is neither empty nor 0; 1: it is;
//! 2: the expression is wrong.

use crate::Run;
use alloc::format;
use alloc::string::{String, ToString};
use posixre::{Regex, Syntax};

/// Deepest nesting of parentheses and prefix words.
const MAX_DEPTH: usize = 64;

struct Expr<'a> {
    words: &'a [String],
    at: usize,
    depth: usize,
}

fn number(s: &str) -> Option<i64> {
    let digits = s.strip_prefix('-').unwrap_or(s);
    (!digits.is_empty() && digits.bytes().all(|b| b.is_ascii_digit())).then(|| s.parse().ok()).flatten()
}

fn truth(s: &str) -> bool {
    !s.is_empty() && number(s) != Some(0)
}

/// The `:` operator: a basic expression anchored at the start. The first group if it has one, else the number
/// of characters matched.
fn matching(text: &str, pattern: &str) -> Result<String, String> {
    let anchored = format!("^{}", pattern.strip_prefix('^').unwrap_or(pattern));
    let regex = Regex::new(&anchored, Syntax::default()).map_err(|e| e.message().to_string())?;
    let grouped = pattern.contains("\\(");
    Ok(match regex.find(text.as_bytes()) {
        Some(m) if grouped => m.group(1).map_or_else(String::new, |(a, b)| text[a..b].to_string()),
        Some(m) => text[m.start()..m.end()].chars().count().to_string(),
        None if grouped => String::new(),
        None => "0".to_string(),
    })
}

impl Expr<'_> {
    fn next(&mut self) -> Result<String, String> {
        let word = self.words.get(self.at).cloned().ok_or("syntax error: missing argument")?;
        self.at += 1;
        Ok(word)
    }

    fn take(&mut self, any: &[&str]) -> Option<String> {
        let word = self.words.get(self.at).filter(|w| any.contains(&w.as_str()))?.clone();
        self.at += 1;
        Some(word)
    }

    /// The operators of each level, weakest first.
    fn level(&mut self, level: usize) -> Result<String, String> {
        const LEVELS: [&[&str]; 6] =
            [&["|"], &["&"], &["<", "<=", "=", "==", "!=", ">=", ">"], &["+", "-"], &["*", "/", "%"], &[":"]];
        let Some(operators) = LEVELS.get(level) else { return self.primary() };
        let mut left = self.level(level + 1)?;
        while let Some(op) = self.take(operators) {
            let right = self.level(level + 1)?;
            left = apply(&op, left, &right)?;
        }
        Ok(left)
    }

    fn primary(&mut self) -> Result<String, String> {
        self.depth += 1;
        if self.depth > MAX_DEPTH {
            return Err("expression too deep".into());
        }
        let word = self.next()?;
        let value = match word.as_str() {
            "(" => {
                let inside = self.level(0)?;
                if self.take(&[")"]).is_none() {
                    return Err("syntax error: expecting ')'".into());
                }
                inside
            }
            ")" => return Err("syntax error: unexpected ')'".into()),
            "+" => self.next()?, // the next word as it stands, even if it is an operator
            "length" => self.primary()?.chars().count().to_string(),
            "match" => {
                let text = self.primary()?;
                matching(&text, &self.primary()?)?
            }
            "index" => {
                let text = self.primary()?;
                let set = self.primary()?;
                text.chars().position(|c| set.contains(c)).map_or(0, |i| i + 1).to_string()
            }
            "substr" => {
                let text = self.primary()?;
                let from = number(&self.primary()?).unwrap_or(0);
                let len = number(&self.primary()?).unwrap_or(0);
                if from < 1 || len < 1 {
                    String::new()
                } else {
                    text.chars().skip(from as usize - 1).take(len as usize).collect()
                }
            }
            _ => word,
        };
        self.depth -= 1;
        Ok(value)
    }
}

fn apply(op: &str, left: String, right: &str) -> Result<String, String> {
    let flag = |b: bool| String::from(if b { "1" } else { "0" });
    Ok(match op {
        "|" => {
            if truth(&left) {
                left
            } else if truth(right) {
                right.to_string()
            } else {
                "0".into()
            }
        }
        "&" => {
            if truth(&left) && truth(right) {
                left
            } else {
                "0".into()
            }
        }
        ":" => matching(&left, right)?,
        "<" | "<=" | "=" | "==" | "!=" | ">=" | ">" => {
            let order = match (number(&left), number(right)) {
                (Some(a), Some(b)) => a.cmp(&b),
                _ => left.as_str().cmp(right),
            };
            flag(match op {
                "<" => order.is_lt(),
                "<=" => order.is_le(),
                "!=" => order.is_ne(),
                ">=" => order.is_ge(),
                ">" => order.is_gt(),
                _ => order.is_eq(),
            })
        }
        _ => {
            let (Some(a), Some(b)) = (number(&left), number(right)) else {
                return Err("non-integer argument".into());
            };
            let result = match op {
                "+" => a.checked_add(b),
                "-" => a.checked_sub(b),
                "*" => a.checked_mul(b),
                _ if b == 0 => return Err("division by zero".into()),
                "/" => a.checked_div(b),
                _ => a.checked_rem(b),
            };
            result.ok_or("result too large")?.to_string()
        }
    })
}

pub fn expr(run: &mut Run, args: &[String]) -> i32 {
    let mut parser = Expr { words: args, at: 0, depth: 0 };
    let result = parser.level(0).and_then(|value| match parser.words.get(parser.at) {
        Some(extra) => Err(format!("syntax error: unexpected argument '{extra}'")),
        None => Ok(value),
    });
    match result {
        Ok(value) => {
            run.print(value.as_bytes());
            run.print(b"\n");
            i32::from(!truth(&value))
        }
        Err(e) => {
            run.warn(&e);
            2
        }
    }
}
