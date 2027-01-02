//! The awk language (POSIX awk with the usual additions). Everything it needs from the system is the trait
//! [`Os`], so it runs and is tested on any computer. See docs/system/awk.md.
#![no_std]

extern crate alloc;

mod ast;
mod format;
mod interp;
mod io;
mod lex;
mod parse;
mod value;

use alloc::format as text;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
pub use io::{Os, Read, Write};

const USAGE: &str = "usage: awk [-F separator] [-v name=value] {-f program-file | program} [name=value | file...]";

/// The longest program.
const MAX_PROGRAM: usize = 1024 * 1024;

fn complain(os: &mut dyn Os, message: &str) -> i32 {
    let line = text!("awk: {message}\n");
    let _ = os.stderr().write(line.as_bytes());
    2
}

fn read_program(os: &mut dyn Os, path: &str, into: &mut Vec<u8>) -> Result<(), String> {
    let mut stream = if path == "-" { os.stdin() } else { os.open(path)? };
    let mut chunk = [0u8; 4096];
    loop {
        let n = stream.read(&mut chunk)?;
        if n == 0 {
            into.push(b'\n');
            return Ok(());
        }
        if into.len() + n > MAX_PROGRAM {
            return Err(String::from("program too long"));
        }
        into.extend_from_slice(&chunk[..n]);
    }
}

/// Runs `awk` with `args` (without the name of the program); the exit status.
pub fn run(os: &mut dyn Os, args: &[String]) -> i32 {
    let mut source = Vec::new();
    let mut from_file = false;
    let mut assignments: Vec<String> = Vec::new();
    let mut separator = None;
    let mut i = 0;
    while let Some(a) = args.get(i) {
        if a == "--" {
            i += 1;
            break;
        }
        let Some(option) = a.strip_prefix('-').filter(|o| !o.is_empty()) else { break };
        i += 1;
        let letter = option.chars().next().unwrap_or(' ');
        if !matches!(letter, 'F' | 'v' | 'f') {
            complain(os, &text!("unknown option -{option}"));
            return complain(os, USAGE);
        }
        let mut value = option[1..].to_string();
        if value.is_empty() {
            let Some(next) = args.get(i) else { return complain(os, USAGE) };
            value = next.clone();
            i += 1;
        }
        match letter {
            'F' => separator = Some(value),
            'v' => assignments.push(value),
            _ => {
                from_file = true;
                if let Err(e) = read_program(os, &value, &mut source) {
                    return complain(os, &text!("{value}: {e}"));
                }
            }
        }
    }
    if !from_file {
        let Some(program) = args.get(i) else { return complain(os, USAGE) };
        source.extend_from_slice(program.as_bytes());
        i += 1;
    }
    let program = match parse::parse(&source) {
        Ok(p) => p,
        Err(e) => return complain(os, &e),
    };
    let mut interpreter = interp::Interpreter::new(&program, os);
    interpreter.arguments(&args[i..]);
    if let Some(mut separator) = separator {
        // as other awks do, `-F t` means a tab
        if separator == "t" {
            separator = "\t".into();
        }
        interpreter.assign_text(&text!("FS={separator}"));
    }
    for assignment in &assignments {
        if !interpreter.assign_text(assignment) {
            drop(interpreter);
            return complain(os, &text!("-v needs name=value, not {assignment}"));
        }
    }
    interpreter.run()
}
