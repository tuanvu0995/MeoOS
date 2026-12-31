//! Options the way the Unix commands take them: `-ab`, `-n5`, `-n 5`, `--` ends them, `-` alone is an operand.

use alloc::string::String;
use alloc::vec::Vec;

pub struct Options {
    /// The letters that were given, each with its value if it takes one, in order.
    pub flags: Vec<(char, String)>,
    pub operands: Vec<String>,
}

impl Options {
    pub fn has(&self, flag: char) -> bool {
        self.flags.iter().any(|f| f.0 == flag)
    }

    /// The value given last.
    pub fn value(&self, flag: char) -> Option<&str> {
        self.flags.iter().rev().find(|f| f.0 == flag).map(|f| f.1.as_str())
    }
}

/// `plain` are the letters that stand alone, `valued` those that take a value. `Err`: an option of neither.
pub fn parse(args: &[String], plain: &str, valued: &str) -> Result<Options, String> {
    let mut out = Options { flags: Vec::new(), operands: Vec::new() };
    let mut i = 0;
    let mut only_operands = false;
    while i < args.len() {
        let a = &args[i];
        i += 1;
        if only_operands || a == "-" || !a.starts_with('-') {
            out.operands.push(a.clone());
            continue;
        }
        if a == "--" {
            only_operands = true;
            continue;
        }
        let mut chars = a[1..].chars();
        while let Some(c) = chars.next() {
            if plain.contains(c) {
                out.flags.push((c, String::new()));
            } else if valued.contains(c) {
                let rest = chars.as_str();
                let value = if !rest.is_empty() {
                    String::from(rest)
                } else {
                    let v = args.get(i).cloned().ok_or_else(|| alloc::format!("option -{c} needs a value"))?;
                    i += 1;
                    v
                };
                out.flags.push((c, value));
                break;
            } else {
                return Err(alloc::format!("unknown option -{c}"));
            }
        }
    }
    Ok(out)
}
