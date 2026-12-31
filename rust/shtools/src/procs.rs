//! pgrep and pkill. There are no signals: pkill ends a task, as `kill` does.

use crate::{args, Run};
use alloc::format;
use alloc::string::String;
use posixre::{Regex, Syntax};

/// `pgrep [-f] [-x] [-l] [-n] [-o] [-v] [-u uid] pattern`; pkill takes a signal (`-9`, `-TERM`) and ignores it.
pub fn pgrep(run: &mut Run, args: &[String], end: bool) -> i32 {
    let mut args = args;
    let signal = |a: &String| {
        let s = a.strip_prefix('-').unwrap_or("");
        !s.is_empty() && (s.bytes().all(|b| b.is_ascii_digit()) || ["HUP", "INT", "KILL", "TERM", "QUIT"].contains(&s))
    };
    if end && args.first().is_some_and(signal) {
        args = &args[1..];
    }
    let options = match args::parse(args, "fxlnovi", "u") {
        Ok(o) if o.operands.len() == 1 => o,
        Ok(_) => {
            run.warn("usage: pgrep [-filnovx] [-u uid] pattern");
            return 2;
        }
        Err(e) => {
            run.warn(&e);
            return 2;
        }
    };
    let pattern = &options.operands[0];
    let syntax = Syntax { extended: true, ignore_case: options.has('i') };
    let regex = match Regex::new(pattern, syntax) {
        Ok(r) => r,
        Err(e) => {
            run.warn(&format!("{pattern}: {}", e.message()));
            return 2;
        }
    };
    let user = match options.value('u').map(str::parse::<u32>) {
        Some(Ok(u)) => Some(u),
        Some(Err(_)) => {
            run.warn("-u takes a user number");
            return 2;
        }
        None => None,
    };
    let own = run.sys.own_pid();
    let mut tasks = match run.sys.tasks() {
        Ok(t) => t,
        Err(e) => {
            run.warn(&e.0);
            return 3;
        }
    };
    tasks.retain(|t| {
        let subject = if options.has('f') && !t.path.is_empty() { &t.path } else { &t.name };
        let found = regex.find(subject.as_bytes());
        let hit = found.is_some_and(|m| !options.has('x') || (m.start() == 0 && m.end() == subject.len()));
        t.pid != own && user.is_none_or(|u| u == t.uid) && (hit != options.has('v'))
    });
    if options.has('n') || options.has('o') {
        // serials only grow: the newest task has the largest one
        tasks.sort_by_key(|t| t.serial);
        let keep = if options.has('n') { tasks.pop() } else { tasks.into_iter().next() };
        tasks = keep.into_iter().collect();
    }
    if tasks.is_empty() {
        return 1;
    }
    let mut status = 0;
    for task in &tasks {
        if end {
            if let Err(e) = run.sys.kill(task.pid, task.serial) {
                run.warn(&format!("{} ({}): {}", task.name, task.pid, e.0));
                status = 1;
            }
        } else if options.has('l') {
            run.print(format!("{} {}\n", task.pid, task.name).as_bytes());
        } else {
            run.print(format!("{}\n", task.pid).as_bytes());
        }
    }
    status
}

/// `killall [-q] [-signal] name...`: ends every task with exactly that name.
pub fn killall(run: &mut Run, args: &[String]) -> i32 {
    let names: alloc::vec::Vec<&String> = args.iter().filter(|a| !a.starts_with('-')).collect();
    let quiet = args.iter().any(|a| a == "-q");
    if names.is_empty() {
        run.warn("usage: killall [-q] name...");
        return 2;
    }
    let own = run.sys.own_pid();
    let tasks = match run.sys.tasks() {
        Ok(t) => t,
        Err(e) => {
            run.warn(&e.0);
            return 1;
        }
    };
    let mut status = 0;
    for name in names {
        let mut found = false;
        for task in tasks.iter().filter(|t| t.name == *name && t.pid != own) {
            found = true;
            if let Err(e) = run.sys.kill(task.pid, task.serial) {
                run.warn(&format!("{name} ({}): {}", task.pid, e.0));
                status = 1;
            }
        }
        if !found {
            if !quiet {
                run.warn(&format!("{name}: no task found"));
            }
            status = 1;
        }
    }
    status
}

/// `nproc`: the processor cores that are running (the first line of /proc/cpus).
pub fn nproc(run: &mut Run, _args: &[String]) -> i32 {
    let text = run.read_all("/proc/cpus").unwrap_or_default();
    let count = String::from_utf8_lossy(&text)
        .split_ascii_whitespace()
        .nth(1)
        .and_then(|n| n.parse::<u32>().ok())
        .filter(|&n| n > 0);
    match count {
        Some(n) => {
            run.print(format!("{n}\n").as_bytes());
            0
        }
        None => {
            run.warn("cannot tell");
            1
        }
    }
}
