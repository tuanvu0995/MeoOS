//! Word expansion. Variables are never split into words, and their contents do not introduce glob patterns.
use crate::{parse, Shell, Sys};
use alloc::string::{String, ToString};
use alloc::vec::Vec;

pub(crate) fn identifier(s: &str) -> bool {
    let mut it = s.bytes();
    it.next().is_some_and(|c| c == b'_' || c.is_ascii_alphabetic())
        && it.all(|c| c == b'_' || c.is_ascii_alphanumeric())
}

impl Shell {
    pub(crate) fn expand_word(&mut self, sys: &mut dyn Sys, word: &str) -> Vec<String> {
        self.expand_inner(sys, word, true)
    }

    pub(crate) fn expand_value(&mut self, sys: &mut dyn Sys, word: &str) -> String {
        self.expand_inner(sys, word, false).join("")
    }

    fn expand_inner(&mut self, sys: &mut dyn Sys, word: &str, allow_glob: bool) -> Vec<String> {
        if word == "\"$@\"" || word == "$@" {
            return self.positional.clone();
        }
        let bytes = word.as_bytes();
        let mut i = 0;
        let mut quote = 0;
        let mut text = String::new();
        let mut pattern = String::new();
        let mut glob = false;
        let mut quoted = false;
        if bytes.first() == Some(&b'~') && (bytes.len() == 1 || bytes[1] == b'/') {
            text.push_str(self.variable("HOME"));
            pattern.push_str(self.variable("HOME"));
            i = 1;
        }
        while i < bytes.len() {
            let c = bytes[i];
            if (c == b'\'' || c == b'"') && (quote == 0 || quote == c) {
                quote = if quote == 0 { c } else { 0 };
                quoted = true;
                i += 1;
                continue;
            }
            if c == b'\\'
                && quote != b'\''
                && i + 1 < bytes.len()
                && (quote == 0 || matches!(bytes[i + 1], b'"' | b'\\' | b'$'))
            {
                i += 1;
                if bytes[i] == b'\n' {
                    i += 1;
                    continue;
                }
                let ch = word[i..].chars().next().unwrap_or('\0');
                text.push(ch);
                pattern.push('\u{1}');
                pattern.push(ch);
                i += ch.len_utf8();
                continue;
            }
            if c == b'$' && quote != b'\'' {
                let mut value = None;
                if bytes.get(i + 1) == Some(&b'(') {
                    if let Ok(end) = parse::substitution_end(bytes, i + 2) {
                        if let Ok(tree) = parse::parse(&word[i + 2..end]) {
                            let vars = self.vars.clone();
                            let exported = self.exported.clone();
                            let exiting = self.exiting;
                            let cwd = sys.cwd();
                            let out = self.execute(sys, &tree, true);
                            self.vars = vars;
                            self.exported = exported;
                            self.exiting = exiting;
                            sys.chdir(&cwd);
                            self.sub_status = Some(out.status);
                            value = Some(out.stdout.trim_end_matches('\n').to_string());
                        }
                        i = end + 1;
                    } else {
                        i += 1;
                    }
                } else if bytes.get(i + 1) == Some(&b'*') {
                    value = Some(self.positional.join(" "));
                    i += 2;
                } else if bytes.get(i + 1) == Some(&b'#') {
                    value = Some(self.positional.len().to_string());
                    i += 2;
                } else if bytes.get(i + 1).is_some_and(u8::is_ascii_digit) {
                    let n = (bytes[i + 1] - b'0') as usize;
                    value = Some(if n == 0 {
                        "msh".into()
                    } else {
                        self.positional.get(n - 1).cloned().unwrap_or_default()
                    });
                    i += 2;
                } else if bytes.get(i + 1) == Some(&b'?') {
                    value = Some(self.status.to_string());
                    i += 2;
                } else {
                    let start = i + 1;
                    let braces = bytes.get(start) == Some(&b'{');
                    let mut end = start + usize::from(braces);
                    let begin = end;
                    while end < bytes.len() && (bytes[end].is_ascii_alphanumeric() || bytes[end] == b'_') {
                        end += 1;
                    }
                    if end > begin && (!braces || bytes.get(end) == Some(&b'}')) {
                        let name = &word[begin..end];
                        value = Some(if braces && name.bytes().all(|c| c.is_ascii_digit()) {
                            let n = name.parse::<usize>().unwrap_or(usize::MAX);
                            if n == 0 {
                                "msh".into()
                            } else {
                                self.positional.get(n - 1).cloned().unwrap_or_default()
                            }
                        } else {
                            self.variable(name).to_string()
                        });
                        i = end + usize::from(braces);
                    } else {
                        text.push('$');
                        pattern.push('$');
                        i += 1;
                    }
                }
                if let Some(v) = value {
                    text.push_str(&v);
                    for ch in v.chars() {
                        if ch != '/' {
                            pattern.push('\u{1}');
                        }
                        pattern.push(ch);
                    }
                }
                continue;
            }
            let ch = word[i..].chars().next().unwrap_or('\0');
            text.push(ch);
            if quote != 0 && ch != '/' {
                pattern.push('\u{1}');
            } else if matches!(ch, '*' | '?' | '[') {
                glob = true;
            }
            pattern.push(ch);
            i += ch.len_utf8();
        }
        if glob && allow_glob {
            let matches = glob_paths(sys, &pattern);
            if !matches.is_empty() {
                return matches;
            }
        }
        if text.is_empty() && !quoted && word.starts_with('$') {
            Vec::new()
        } else {
            alloc::vec![text]
        }
    }
}

// A control byte escapes a literal character in an internal pattern.
fn matches(pattern: &str, name: &str) -> bool {
    fn go(p: &[char], n: &[char]) -> bool {
        if p.is_empty() {
            return n.is_empty();
        }
        match p[0] {
            '\u{1}' => p.len() > 1 && n.first() == p.get(1) && go(&p[2..], &n[1..]),
            '*' => go(&p[1..], n) || (!n.is_empty() && go(p, &n[1..])),
            '?' => !n.is_empty() && go(&p[1..], &n[1..]),
            '[' => {
                if let Some(end) = p.iter().position(|&c| c == ']') {
                    if n.is_empty() || end < 2 {
                        return false;
                    }
                    let mut j = 1;
                    let mut found = false;
                    while j < end {
                        if j + 2 < end && p[j + 1] == '-' {
                            found |= p[j] <= n[0] && n[0] <= p[j + 2];
                            j += 3;
                        } else {
                            found |= p[j] == n[0];
                            j += 1;
                        }
                    }
                    found && go(&p[end + 1..], &n[1..])
                } else {
                    n.first() == Some(&'[') && go(&p[1..], &n[1..])
                }
            }
            c => n.first() == Some(&c) && go(&p[1..], &n[1..]),
        }
    }
    go(&pattern.chars().collect::<Vec<_>>(), &name.chars().collect::<Vec<_>>())
}

fn glob_paths(sys: &mut dyn Sys, pattern: &str) -> Vec<String> {
    let mut paths = if pattern.starts_with('/') {
        alloc::vec![String::from("/")]
    } else {
        alloc::vec![String::new()]
    };
    for part in pattern.split('/').filter(|p| !p.is_empty()) {
        let wild = part.chars().any(|c| matches!(c, '*' | '?' | '['));
        let mut next = Vec::new();
        for base in paths {
            let join = |name: &str| {
                if base.is_empty() {
                    name.into()
                } else if base == "/" {
                    alloc::format!("/{name}")
                } else {
                    alloc::format!("{base}/{name}")
                }
            };
            if wild {
                let dir = if base.is_empty() { "." } else { &base };
                for (name, _) in sys.entries(dir) {
                    if (!name.starts_with('.') || part.starts_with('.')) && matches(part, &name) {
                        next.push(join(&name));
                    }
                }
            } else {
                let path = join(&part.replace('\u{1}', ""));
                if sys.exists(&path) {
                    next.push(path);
                }
            }
        }
        paths = next;
    }
    paths.sort();
    paths
}
