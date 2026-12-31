//! Completion and terminal display for the interactive shell.
use crate::{editor::Editor, Shell, Sys};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

const BUILTINS: &[&str] = &[
    "cd", "pwd", "exit", "export", "unset", "history", "echo", "test", "[", "true", "false",
];

impl Shell {
    /// Names that can complete the word at the cursor.
    pub fn completions(&self, sys: &mut dyn Sys, line: &str, cursor: usize) -> Vec<String> {
        let before = &line[..cursor];
        let (start, command) = completion_start(before);
        let raw = &before[start..];
        let mut literal = String::new();
        let mut escape = false;
        for c in raw.chars() {
            if escape {
                literal.push(c);
                escape = false;
            } else if c == '\\' {
                escape = true;
            } else if c != '\'' && c != '"' {
                literal.push(c);
            }
        }
        let word = literal.as_str();
        let mut names = Vec::new();
        if command && !word.contains('/') {
            names.extend(
                BUILTINS
                    .iter()
                    .filter(|s| s.starts_with(word))
                    .map(|s| String::from(*s)),
            );
            let path = String::from(self.variable("PATH"));
            for dir in path.split(':') {
                let dir = if dir.is_empty() { "." } else { dir };
                for (name, folder) in sys.entries(dir) {
                    if !folder && name.starts_with(word) && sys.executable(&format!("{dir}/{name}")) {
                        names.push(name);
                    }
                }
            }
        } else {
            let expanded = if let Some(rest) = word.strip_prefix("~/") {
                format!("{}/{rest}", self.variable("HOME"))
            } else {
                String::from(word)
            };
            let (dir, prefix) = expanded.rsplit_once('/').map_or((".", expanded.as_str()), |(d, p)| {
                (if d.is_empty() { "/" } else { d }, p)
            });
            let display_prefix = word.rsplit_once('/').map_or("", |(d, _)| &word[..d.len() + 1]);
            for (name, folder) in sys.entries(dir) {
                if name.starts_with(prefix) && (!name.starts_with('.') || prefix.starts_with('.')) {
                    names.push(format!("{display_prefix}{name}{}", if folder { "/" } else { "" }));
                }
            }
        }
        names.sort();
        names.dedup();
        for name in &mut names {
            let mut escaped = String::new();
            for c in name.chars() {
                if c.is_whitespace() || "|&;<>\\\"'$*?[]()".contains(c) {
                    escaped.push('\\');
                }
                escaped.push(c);
            }
            *name = escaped;
        }
        names
    }
}

impl Shell {
    /// Colour commands, operators, quotes, variables, paths and comments without expanding the line.
    pub fn highlight(&self, sys: &mut dyn Sys, line: &str) -> String {
        let path = String::from(self.variable("PATH"));
        let mut known = |word: &str| {
            if BUILTINS.contains(&word) {
                return true;
            }
            if word.contains('/') {
                return sys.executable(word);
            }
            path.split(':')
                .any(|dir| sys.executable(&format!("{}/{word}", if dir.is_empty() { "." } else { dir })))
        };
        highlight_with(line, &mut known)
    }
}

fn highlight_with(line: &str, known: &mut dyn FnMut(&str) -> bool) -> String {
    let mut out = String::new();
    let mut chars = line.char_indices().peekable();
    let mut command = true;
    let mut colour = 0;
    while let Some((i, c)) = chars.next() {
        let (end, next) = if c == '#' {
            (line.len(), 34)
        } else if c.is_whitespace() {
            (i + c.len_utf8(), 0)
        } else if "|&;<>".contains(c) {
            if "|&;".contains(c) {
                command = true;
            }
            (i + c.len_utf8(), 36)
        } else if c == '\'' || c == '"' {
            let mut end = i + 1;
            let mut escape = false;
            while let Some(&(j, ch)) = chars.peek() {
                chars.next();
                end = j + ch.len_utf8();
                if ch == c && !escape {
                    break;
                }
                escape = ch == '\\' && !escape && c == '"';
            }
            command = false;
            (end, 33)
        } else if c == '$' {
            let mut end = i + 1;
            while let Some(&(j, ch)) = chars.peek() {
                if !ch.is_ascii_alphanumeric() && ch != '_' && ch != '?' {
                    break;
                }
                chars.next();
                end = j + ch.len_utf8();
            }
            command = false;
            (end, 35)
        } else {
            let mut end = i + c.len_utf8();
            while let Some(&(j, ch)) = chars.peek() {
                if ch.is_whitespace() || "|&;<>\"'$#".contains(ch) {
                    break;
                }
                chars.next();
                end = j + ch.len_utf8();
            }
            let word = &line[i..end];
            let col = if command {
                if known(word) {
                    32
                } else {
                    31
                }
            } else {
                0
            };
            command = false;
            (end, col)
        };
        if next != colour {
            if next == 0 {
                out.push_str("\x1b[0m");
            } else {
                out.push_str(&format!("\x1b[{next}m"));
            }
            colour = next;
        }
        out.push_str(&line[i..end]);
        while chars.peek().is_some_and(|(j, _)| *j < end) {
            chars.next();
        }
    }
    if colour != 0 {
        out.push_str("\x1b[0m");
    }
    out
}

/// Colour a line without consulting the system for command names.
pub fn highlight(line: &str) -> String {
    highlight_with(line, &mut |word| BUILTINS.contains(&word))
}

/// Position after printing text, accounting for wide characters at the right edge.
pub fn position(text: &str, columns: usize, width: fn(char) -> usize) -> (usize, usize) {
    let columns = columns.max(2);
    let (mut row, mut col) = (0, 0);
    for c in text.chars() {
        let n = width(c).min(2);
        if n > 0 && col + n > columns {
            row += 1;
            col = 0;
        }
        col += n;
    }
    // Autowrap occurs on the next printable character after the last column.
    (row, col.min(columns - 1))
}

/// Repaint the editor. Returns the cursor's new row relative to the prompt.
pub fn render(
    editor: &Editor,
    prompt: &str,
    columns: usize,
    previous_row: usize,
    painted: Option<&str>,
    width: fn(char) -> usize,
) -> (String, usize) {
    let mut out = String::from("\r");
    if previous_row > 0 {
        out.push_str(&format!("\x1b[{previous_row}A"));
    }
    out.push_str("\x1b[J");
    out.push_str(prompt);
    if let Some(painted) = painted {
        out.push_str(painted);
        if !editor.suggestion().is_empty() {
            out.push_str("\x1b[90m");
            out.push_str(editor.suggestion());
            out.push_str("\x1b[0m");
        }
    } else {
        out.push_str(&editor.line);
    }
    let (row, col) = position(&format!("{prompt}{}", &editor.line[..editor.cursor]), columns, width);
    out.push('\r');
    let end = position(
        &format!(
            "{prompt}{}{}",
            editor.line,
            if painted.is_some() { editor.suggestion() } else { "" }
        ),
        columns,
        width,
    )
    .0;
    if end > row {
        out.push_str(&format!("\x1b[{}A", end - row));
    }
    if col > 0 {
        out.push_str(&format!("\x1b[{col}C"));
    }
    (out, row)
}

// Find the current shell word and whether it starts a command.
pub(crate) fn completion_start(before: &str) -> (usize, bool) {
    let mut start = 0;
    let mut command = true;
    let mut word = false;
    let mut redirection = false;
    let mut quote = '\0';
    let mut escape = false;
    for (i, c) in before.char_indices() {
        if escape {
            escape = false;
            word = true;
            continue;
        }
        if c == '\\' && quote != '\'' {
            escape = true;
            word = true;
            continue;
        }
        if quote != '\0' {
            if c == quote {
                quote = '\0';
            }
            continue;
        }
        if c == '\'' || c == '"' {
            quote = c;
            word = true;
            continue;
        }
        if c.is_whitespace() || "|&;<>".contains(c) {
            if word {
                if !redirection {
                    command = false;
                }
                redirection = false;
            }
            word = false;
            start = i + c.len_utf8();
            if "|&;".contains(c) {
                command = true;
                redirection = false;
            }
            if "<>".contains(c) {
                redirection = true;
            }
        } else {
            word = true;
        }
    }
    (start, command && !redirection)
}
