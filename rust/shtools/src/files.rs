//! cmp, mktemp, realpath and readlink.

use crate::{args, Run, Stream};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// Fills `buf` unless the input ends first; how much was read.
fn fill(stream: &mut dyn Stream, buf: &mut [u8]) -> crate::Result<usize> {
    let mut n = 0;
    while n < buf.len() {
        let got = stream.read(&mut buf[n..])?;
        if got == 0 {
            break;
        }
        n += got;
    }
    Ok(n)
}

/// `cmp [-s] [-l] file1 [file2]`: 0 the same, 1 different, 2 trouble.
pub fn cmp(run: &mut Run, args: &[String]) -> i32 {
    let options = match args::parse(args, "sl", "") {
        Ok(o) if (1..=2).contains(&o.operands.len()) => o,
        Ok(_) => {
            run.warn("usage: cmp [-s] [-l] file1 [file2]");
            return 2;
        }
        Err(e) => {
            run.warn(&e);
            return 2;
        }
    };
    let names = [options.operands[0].clone(), options.operands.get(1).cloned().unwrap_or_else(|| "-".into())];
    let mut streams = Vec::new();
    for name in &names {
        match run.input(name) {
            Ok(s) => streams.push(s),
            Err(e) => {
                run.warn(&format!("{name}: {}", e.0));
                return 2;
            }
        }
    }
    let (mut a, mut b) = (alloc::vec![0u8; 32 * 1024], alloc::vec![0u8; 32 * 1024]);
    let (mut byte, mut line, mut status) = (0u64, 1u64, 0);
    loop {
        let na = fill(streams[0].as_mut(), &mut a);
        let nb = fill(streams[1].as_mut(), &mut b);
        let (Ok(na), Ok(nb)) = (na, nb) else {
            run.warn("read error");
            return 2;
        };
        let common = na.min(nb);
        for i in 0..common {
            if a[i] != b[i] {
                status = 1;
                if options.has('l') {
                    run.print(format!("{} {:o} {:o}\n", byte + i as u64 + 1, a[i], b[i]).as_bytes());
                    continue;
                }
                if !options.has('s') {
                    let text = format!("{} {} differ: byte {}, line {line}\n", names[0], names[1], byte + i as u64 + 1);
                    run.print(text.as_bytes());
                }
                return 1;
            }
            if a[i] == b'\n' {
                line += 1;
            }
        }
        byte += common as u64;
        if na != nb {
            if !options.has('s') {
                let shorter = if na < nb { &names[0] } else { &names[1] };
                run.warn(&format!("EOF on {shorter} after byte {byte}"));
            }
            return 1;
        }
        if na == 0 {
            return status;
        }
    }
}

/// `mktemp [-d] [-q] [-u] [-t] [-p dir] [template]`
pub fn mktemp(run: &mut Run, args: &[String]) -> i32 {
    let options = match args::parse(args, "dqut", "p") {
        Ok(o) if o.operands.len() <= 1 => o,
        Ok(_) => {
            run.warn("usage: mktemp [-d] [-q] [-u] [-p dir] [template]");
            return 1;
        }
        Err(e) => {
            run.warn(&e);
            return 1;
        }
    };
    let given = options.operands.first();
    let temp_dir = || String::from("/tmp");
    // with no template, or with -p or -t, the file goes into a temporary folder; a template alone is a path
    let folder = match (options.value('p'), given) {
        (Some(dir), _) => Some(String::from(dir)),
        (None, None) => Some(run.sys.env("TMPDIR").unwrap_or_else(temp_dir)),
        (None, Some(_)) if options.has('t') => Some(run.sys.env("TMPDIR").unwrap_or_else(temp_dir)),
        _ => None,
    };
    let template = given.cloned().unwrap_or_else(|| "tmp.XXXXXXXXXX".into());
    let stem = template.trim_end_matches('X');
    let random = template.len() - stem.len();
    if random < 3 {
        run.warn(&format!("too few X's in template '{template}'"));
        return 1;
    }
    const LETTERS: &[u8] = b"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for _ in 0..100 {
        let mut bytes = alloc::vec![0u8; random];
        if !run.sys.random(&mut bytes) {
            run.warn("no random numbers yet");
            return 1;
        }
        let mut name = String::from(stem);
        name.extend(bytes.iter().map(|&b| LETTERS[b as usize % LETTERS.len()] as char));
        let path = match &folder {
            Some(dir) => format!("{}/{name}", dir.trim_end_matches('/')),
            None => name,
        };
        let made = if options.has('u') {
            match run.sys.stat(&path) {
                Ok(None) => Ok(()),
                _ => Err(crate::Error("File exists".into())),
            }
        } else if options.has('d') {
            run.sys.create_private_dir(&path)
        } else {
            run.sys.create_private(&path)
        };
        match made {
            Ok(()) => {
                run.print(format!("{path}\n").as_bytes());
                return 0;
            }
            // a name that is taken: another one; anything else will not get better
            Err(_) if run.sys.stat(&path).is_ok_and(|m| m.is_some()) => {}
            Err(e) => {
                if !options.has('q') {
                    run.warn(&format!("failed to create '{path}': {}", e.0));
                }
                return 1;
            }
        }
    }
    run.warn("no free name found");
    1
}

/// `path` made absolute against `cwd`, without `.`, `..` and repeated slashes.
pub(crate) fn absolute(cwd: &str, path: &str) -> String {
    let mut parts: Vec<&str> = Vec::new();
    let base = if path.starts_with('/') { "" } else { cwd };
    for part in base.split('/').chain(path.split('/')) {
        match part {
            "" | "." => {}
            ".." => {
                parts.pop();
            }
            p => parts.push(p),
        }
    }
    let mut out = String::from("/");
    out += &parts.join("/");
    out
}

#[derive(PartialEq)]
enum Must {
    /// Everything but the last part must exist (the default).
    Parent,
    All,
    Nothing,
}

fn resolve(run: &mut Run, path: &str, must: &Must) -> Result<String, String> {
    const MISSING: &str = "No such file or directory";
    if path.is_empty() {
        return Err(MISSING.into());
    }
    let cwd = run.sys.current_dir();
    let full = absolute(&cwd, path);
    let is_dir = |run: &mut Run, p: &str| matches!(run.sys.stat(p), Ok(Some(m)) if m.is_dir);
    // what exists comes back with every link resolved
    if let Some(real) = run.sys.resolved(&full) {
        return if path.ends_with('/') && !is_dir(run, &real) { Err("Not a directory".into()) } else { Ok(real) };
    }
    let (folder, name) = match full.rfind('/') {
        Some(0) | None => ("/", &full[1..]),
        Some(i) => (&full[..i], &full[i + 1..]),
    };
    let join = |f: &str| if f == "/" { format!("/{name}") } else { format!("{f}/{name}") };
    match (must, run.sys.resolved(folder)) {
        (Must::All, _) => Err(MISSING.into()),
        (Must::Nothing, real) => Ok(real.map(|f| join(&f)).unwrap_or(full)),
        (Must::Parent, Some(real)) if is_dir(run, &real) => Ok(join(&real)),
        (Must::Parent, Some(_)) => Err("Not a directory".into()),
        (Must::Parent, None) => Err(MISSING.into()),
    }
}

fn print_resolved(run: &mut Run, paths: &[String], must: &Must, quiet: bool) -> i32 {
    let mut status = 0;
    for path in paths {
        match resolve(run, path, must) {
            Ok(full) => run.print(format!("{full}\n").as_bytes()),
            Err(e) => {
                if !quiet {
                    run.warn(&format!("{path}: {e}"));
                }
                status = 1;
            }
        }
    }
    status
}

/// `realpath [-e] [-m] [-q] path...`: the path with no symbolic link, `.` or `..` in it.
pub fn realpath(run: &mut Run, args: &[String]) -> i32 {
    let options = match args::parse(args, "emqs", "") {
        Ok(o) if !o.operands.is_empty() => o,
        Ok(_) => {
            run.warn("usage: realpath [-e] [-m] [-q] path...");
            return 2;
        }
        Err(e) => {
            run.warn(&e);
            return 2;
        }
    };
    let must = if options.has('e') { Must::All } else if options.has('m') { Must::Nothing } else { Must::Parent };
    print_resolved(run, &options.operands, &must, options.has('q'))
}

/// `readlink [-f|-e|-m] [-n] path...`. Without -f, -e or -m it prints what a symbolic link says, and fails for
/// anything that is no link.
pub fn readlink(run: &mut Run, args: &[String]) -> i32 {
    let options = match args::parse(args, "femqn", "") {
        Ok(o) if !o.operands.is_empty() => o,
        Ok(_) => {
            run.warn("usage: readlink [-f|-e|-m] [-n] path...");
            return 2;
        }
        Err(e) => {
            run.warn(&e);
            return 2;
        }
    };
    let must = if options.has('e') {
        Must::All
    } else if options.has('m') {
        Must::Nothing
    } else if options.has('f') {
        Must::Parent
    } else {
        let end = if options.has('n') { "" } else { "\n" };
        let mut status = 0;
        for path in &options.operands {
            match run.sys.read_link(path) {
                Some(to) => run.print(format!("{to}{end}").as_bytes()),
                None => status = 1,
            }
        }
        return status;
    };
    print_resolved(run, &options.operands, &must, true)
}
