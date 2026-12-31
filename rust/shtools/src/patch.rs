//! patch: applies a unified diff. A hunk is looked for at its stated place, then further and further from it,
//! then again with up to two lines of context at its ends left out. A file is replaced as a whole, through a
//! temporary file. Names that leave the folder patch works in are refused.

use crate::diff::lines;
use crate::{args, Run};
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

struct Hunk<'a> {
    old_start: usize,
    /// (mark, line with its end): ' ' stays, '-' goes, '+' comes.
    lines: Vec<(u8, &'a [u8])>,
}

struct FilePatch<'a> {
    old: String,
    new: String,
    hunks: Vec<Hunk<'a>>,
}

/// The name in a `---` or `+++` line: up to a tab (a date may follow).
fn header_name(line: &[u8]) -> String {
    let text = String::from_utf8_lossy(&line[4..]);
    text.split('\t').next().unwrap_or("").trim_end().to_string()
}

/// `@@ -a[,b] +c[,d] @@`: (a, b, d)
fn hunk_header(line: &[u8]) -> Option<(usize, usize, usize)> {
    let text = core::str::from_utf8(line).ok()?.strip_prefix("@@ -")?;
    let (old, rest) = text.split_once(" +")?;
    let (new, _) = rest.split_once(" @@")?;
    let pair = |s: &str| -> Option<(usize, usize)> {
        let (a, b) = s.split_once(',').unwrap_or((s, "1"));
        Some((a.parse().ok()?, b.parse().ok()?))
    };
    let (start, old_count) = pair(old)?;
    Some((start, old_count, pair(new)?.1))
}

fn parse(text: &[u8]) -> Result<Vec<FilePatch<'_>>, &'static str> {
    let all = lines(text);
    let mut files: Vec<FilePatch> = Vec::new();
    let mut i = 0;
    while i < all.len() {
        if all[i].starts_with(b"--- ") && all.get(i + 1).is_some_and(|l| l.starts_with(b"+++ ")) {
            files.push(FilePatch { old: header_name(all[i]), new: header_name(all[i + 1]), hunks: Vec::new() });
            i += 2;
            continue;
        }
        let Some((old_start, mut old, mut new)) = hunk_header(all[i]) else {
            i += 1; // text around the diff
            continue;
        };
        let file = files.last_mut().ok_or("a hunk before any file name")?;
        let mut hunk = Hunk { old_start, lines: Vec::new() };
        i += 1;
        while old > 0 || new > 0 {
            let line = *all.get(i).ok_or("the patch ends inside a hunk")?;
            i += 1;
            // some tools strip the blank of an empty context line
            let (mark, body) = if line == b"\n" { (b' ', line) } else { (line[0], &line[1..]) };
            match mark {
                b' ' if old > 0 && new > 0 => (old, new) = (old - 1, new - 1),
                b'-' if old > 0 => old -= 1,
                b'+' if new > 0 => new -= 1,
                b'\\' => {
                    strip_newline(&mut hunk);
                    continue;
                }
                _ => return Err("damaged hunk"),
            }
            hunk.lines.push((mark, body));
        }
        if all.get(i).is_some_and(|l| l.starts_with(b"\\")) {
            strip_newline(&mut hunk);
            i += 1;
        }
        file.hunks.push(hunk);
    }
    Ok(files)
}

/// "\ No newline at end of file": the line before has no line end.
fn strip_newline(hunk: &mut Hunk) {
    if let Some(last) = hunk.lines.last_mut() {
        last.1 = last.1.strip_suffix(b"\n").unwrap_or(last.1);
    }
}

/// Where `want` stands in `have`, at or after `floor`, nearest to `guess`.
fn locate(have: &[Vec<u8>], want: &[&[u8]], guess: usize, floor: usize) -> Option<usize> {
    if want.len() > have.len() {
        return None;
    }
    let last = have.len() - want.len();
    let fits = |at: usize| at >= floor && at <= last && want.iter().enumerate().all(|(i, w)| have[at + i] == *w);
    let guess = guess.min(last);
    (0..=have.len()).find_map(|d| {
        if d <= guess && fits(guess - d) {
            Some(guess - d)
        } else if fits(guess + d) {
            Some(guess + d)
        } else {
            None
        }
    })
}

/// Applies the hunks to the lines; the numbers (from 1) of those that did not fit.
fn apply(text: &mut Vec<Vec<u8>>, hunks: &[Hunk], reverse: bool) -> Vec<usize> {
    let (remove, insert) = if reverse { (b'+', b'-') } else { (b'-', b'+') };
    let mut failed = Vec::new();
    let mut moved: isize = 0; // what earlier hunks added or removed
    let mut floor = 0;
    for (number, hunk) in hunks.iter().enumerate() {
        let leading = hunk.lines.iter().take_while(|l| l.0 == b' ').count();
        let trailing = hunk.lines.iter().rev().take_while(|l| l.0 == b' ').count();
        // Less context on one side than on the other means that the file ends (or starts) there. Without this, a
        // patch that added lines at the end would fit again and again.
        let at_end = trailing < leading;
        let at_start = leading < trailing && hunk.old_start <= 1;
        let done = (0..=2usize).find_map(|fuzz| {
            let front = fuzz.min(leading);
            let back = fuzz.min(trailing);
            let part = &hunk.lines[front..hunk.lines.len() - back];
            let want: Vec<&[u8]> = part.iter().filter(|l| l.0 == b' ' || l.0 == remove).map(|l| l.1).collect();
            // the header counts from 1; a hunk that only adds names the line it goes after
            let mut start = hunk.old_start as isize - isize::from(!want.is_empty() || front > 0);
            start += front as isize + moved;
            let at = if want.is_empty() {
                (start.max(floor as isize) as usize).min(text.len())
            } else {
                locate(text, &want, start.max(0) as usize, floor)?
            };
            if (at_end && at + want.len() + back != text.len()) || (at_start && at != front) {
                return None;
            }
            let put: Vec<Vec<u8>> =
                part.iter().filter(|l| l.0 == b' ' || l.0 == insert).map(|l| l.1.to_vec()).collect();
            moved += put.len() as isize - want.len() as isize + at as isize - start;
            floor = at + put.len();
            text.splice(at..at + want.len(), put);
            Some(())
        });
        if done.is_none() {
            failed.push(number + 1);
        }
    }
    failed
}

/// The file a patch means: the name with `strip` leading parts removed, or without -p its last part.
fn target(name: &str, strip: Option<usize>) -> Option<String> {
    if name == "/dev/null" {
        return None;
    }
    let out = match strip {
        None => String::from(name.rsplit('/').next().unwrap_or(name)),
        Some(n) => name.splitn(n + 1, '/').nth(n)?.to_string(),
    };
    let safe = !out.is_empty() && !out.starts_with('/') && !out.split('/').any(|p| p == "..");
    safe.then_some(out)
}

/// The new contents of `path` in one step. Through a symbolic link it is the file the link leads to that changes,
/// with its own mode; the link stays.
fn replace(run: &mut Run, path: &str, data: &[u8]) -> crate::Result<()> {
    let path = &run.sys.resolved(path).unwrap_or_else(|| path.into());
    let mut tag = [0u8; 8];
    let tag = if run.sys.random(&mut tag) { u64::from_le_bytes(tag) } else { run.sys.own_pid() as u64 };
    let temporary = format!("{path}.patch-{tag:016x}");
    let mode = run.sys.stat(path)?.map_or(0o644, |m| m.mode & 0o777);
    // a new name of its own, which nobody else can have put there or open
    let written = run.sys.create_private(&temporary).and_then(|()| run.sys.create(&temporary)).and_then(|mut f| f.write_all(data));
    let done = written
        .and_then(|()| run.sys.set_mode(&temporary, mode))
        .and_then(|()| run.sys.rename(&temporary, path));
    if done.is_err() {
        let _ = run.sys.remove(&temporary);
    }
    done
}

/// `patch [-p N] [-R] [-i patchfile] [-d dir] [--dry-run] [file]`: 0 all applied, 1 some hunks did not fit,
/// 2 trouble.
pub fn patch(run: &mut Run, args: &[String]) -> i32 {
    let dry = args.iter().any(|a| a == "--dry-run");
    let args: Vec<String> = args.iter().filter(|a| *a != "--dry-run").cloned().collect();
    let options = match args::parse(&args, "Rs", "pid") {
        Ok(o) if o.operands.len() <= 2 => o,
        Ok(_) => {
            run.warn("usage: patch [-p N] [-R] [-s] [-d dir] [-i patchfile] [--dry-run] [file [patchfile]]");
            return 2;
        }
        Err(e) => {
            run.warn(&e);
            return 2;
        }
    };
    let strip = match options.value('p').map(str::parse::<usize>) {
        Some(Ok(n)) => Some(n),
        Some(Err(_)) => {
            run.warn("-p takes a number");
            return 2;
        }
        None => None,
    };
    let source = options.value('i').or(options.operands.get(1).map(String::as_str)).unwrap_or("-");
    let text = match run.read_all(source) {
        Ok(t) => t,
        Err(e) => {
            run.warn(&format!("{source}: {}", e.0));
            return 2;
        }
    };
    let files = match parse(&text) {
        Ok(f) if !f.is_empty() => f,
        Ok(_) => {
            run.warn("no unified diff found in the input");
            return 2;
        }
        Err(e) => {
            run.warn(e);
            return 2;
        }
    };
    let folder = options.value('d').map(|d| format!("{}/", d.trim_end_matches('/'))).unwrap_or_default();
    let reverse = options.has('R');
    let mut status = 0;
    for file in &files {
        let (old, new) = if reverse { (&file.new, &file.old) } else { (&file.old, &file.new) };
        let named = options.operands.first().cloned();
        let (creates, deletes) = (old == "/dev/null", new == "/dev/null");
        let name = named.or_else(|| {
            let candidates: Vec<String> = [new, old].iter().filter_map(|n| target(n, strip)).collect();
            let exists = |run: &mut Run, n: &String| run.sys.stat(&format!("{folder}{n}")).is_ok_and(|m| m.is_some());
            candidates.iter().find(|n| exists(run, n)).or(candidates.first().filter(|_| creates)).cloned()
        });
        let Some(name) = name else {
            run.warn(&format!("cannot find the file for '{new}' (or the name is not allowed); use -p"));
            status = 1;
            continue;
        };
        let path = format!("{folder}{name}");
        let exists = run.sys.stat(&path).is_ok_and(|m| m.is_some());
        if creates && exists {
            run.warn(&format!("{name}: exists already; not created (patched before?)"));
            status = 1;
            continue;
        }
        let data = match if creates { Ok(Vec::new()) } else { run.read_all(&path) } {
            Ok(d) => d,
            Err(e) => {
                run.warn(&format!("{name}: {}", e.0));
                status = 2;
                continue;
            }
        };
        let mut content: Vec<Vec<u8>> = lines(&data).into_iter().map(<[u8]>::to_vec).collect();
        let failed = apply(&mut content, &file.hunks, reverse);
        if !options.has('s') {
            run.print(format!("{}patching file {name}\n", if dry { "checking: " } else { "" }).as_bytes());
        }
        for number in &failed {
            run.print(format!("Hunk #{number} FAILED\n").as_bytes());
        }
        if !failed.is_empty() {
            // nothing of the file is written when a part of its patch does not fit
            run.warn(&format!("{name}: {} of {} hunks failed; the file is unchanged", failed.len(), file.hunks.len()));
            status = 1;
            continue;
        }
        if dry {
            continue;
        }
        let out: Vec<u8> = content.concat();
        let done = if deletes && out.is_empty() {
            run.sys.remove(&path)
        } else {
            if let Some((parent, _)) = path.rsplit_once('/') {
                let mut at = String::new();
                for part in parent.split('/') {
                    at += part;
                    if !at.is_empty() && run.sys.stat(&at).is_ok_and(|m| m.is_none()) {
                        let _ = run.sys.create_dir(&at);
                    }
                    at.push('/');
                }
            }
            replace(run, &path, &out)
        };
        if let Err(e) = done {
            run.warn(&format!("{name}: {}", e.0));
            status = 2;
        }
    }
    status
}
