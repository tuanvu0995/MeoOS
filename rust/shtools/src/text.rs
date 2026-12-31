//! od, comm, paste, nl, rev, tac and split.

use crate::lines::Lines;
use crate::{args, Run, Stream};
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

fn open_lines(run: &mut Run, path: &str) -> Option<Lines> {
    match run.input(path) {
        Ok(s) => Some(Lines::new(s)),
        Err(e) => {
            run.warn(&format!("{path}: {}", e.0));
            None
        }
    }
}

/// The operands, or `-` when there are none.
fn or_stdin(operands: &[String]) -> Vec<String> {
    if operands.is_empty() {
        alloc::vec![String::from("-")]
    } else {
        operands.to_vec()
    }
}

fn usage(run: &mut Run, text: &str) -> i32 {
    run.warn(&format!("usage: {text}"));
    2
}

/// Feeds every line of every file to `each`; the status.
fn for_each_line(run: &mut Run, files: &[String], mut each: impl FnMut(&mut Run, &[u8])) -> i32 {
    let mut status = 0;
    let mut line = Vec::new();
    for file in &or_stdin(files) {
        let Some(mut input) = open_lines(run, file) else {
            status = 1;
            continue;
        };
        loop {
            match input.next(&mut line) {
                Ok(true) => each(run, &line),
                Ok(false) => break,
                Err(e) => {
                    run.warn(&format!("{file}: {}", e.0));
                    status = 1;
                    break;
                }
            }
            if run.write_failed {
                return 1;
            }
        }
    }
    status
}

/// `rev [file...]`: each line backwards, character by character.
pub fn rev(run: &mut Run, args: &[String]) -> i32 {
    let Ok(options) = args::parse(args, "", "") else { return usage(run, "rev [file...]") };
    for_each_line(run, &options.operands, |run, line| {
        let mut at = 0;
        let mut spans = Vec::new();
        while let Some((_, n)) = posixre::char_at(line, at) {
            spans.push((at, at + n));
            at += n;
        }
        for &(a, b) in spans.iter().rev() {
            run.print(&line[a..b]);
        }
        run.print(b"\n");
    })
}

/// `nl [-b a|t|n] [-w width] [-s sep] [-v first] [-i step] [file...]`
pub fn nl(run: &mut Run, args: &[String]) -> i32 {
    const USAGE: &str = "nl [-b a|t|n] [-w width] [-s sep] [-v first] [-i step] [file...]";
    let Ok(options) = args::parse(args, "", "bwsvi") else { return usage(run, USAGE) };
    let number = |flag, default: i64| options.value(flag).map_or(Some(default), |v| v.parse().ok());
    let (Some(width), Some(mut at), Some(step)) = (number('w', 6), number('v', 1), number('i', 1)) else {
        return usage(run, USAGE);
    };
    let style = options.value('b').unwrap_or("t").to_string();
    if !["a", "t", "n"].contains(&style.as_str()) || !(1..=20).contains(&width) {
        return usage(run, USAGE);
    }
    let separator = options.value('s').unwrap_or("\t").to_string();
    for_each_line(run, &options.operands, |run, line| {
        if style == "a" || (style == "t" && !line.is_empty()) {
            run.print(format!("{at:>w$}{separator}", w = width as usize).as_bytes());
            at = at.saturating_add(step);
        } else {
            run.print(format!("{:w$}", "", w = width as usize + separator.len()).as_bytes());
        }
        run.print(line);
        run.print(b"\n");
    })
}

/// `tac [file...]`: the lines of each file from the last to the first.
pub fn tac(run: &mut Run, args: &[String]) -> i32 {
    let Ok(options) = args::parse(args, "", "") else { return usage(run, "tac [file...]") };
    let mut status = 0;
    for file in &or_stdin(&options.operands) {
        match run.read_all(file) {
            Ok(data) => {
                for line in crate::diff::lines(&data).iter().rev() {
                    run.print(line);
                }
            }
            Err(e) => {
                run.warn(&format!("{file}: {}", e.0));
                status = 1;
            }
        }
    }
    status
}

/// `comm [-123] file1 file2`: lines only in the first, only in the second, and in both; the files are sorted.
pub fn comm(run: &mut Run, args: &[String]) -> i32 {
    let options = match args::parse(args, "123", "") {
        Ok(o) if o.operands.len() == 2 => o,
        _ => return usage(run, "comm [-123] file1 file2"),
    };
    let (Some(mut first), Some(mut second)) =
        (open_lines(run, &options.operands[0]), open_lines(run, &options.operands[1]))
    else {
        return 1;
    };
    let shown = [!options.has('1'), !options.has('2'), !options.has('3')];
    let (mut a, mut b) = (Vec::new(), Vec::new());
    let mut more = [first.next(&mut a), second.next(&mut b)];
    while !run.write_failed {
        let (Ok(has_a), Ok(has_b)) = (&more[0], &more[1]) else {
            run.warn("read error");
            return 1;
        };
        let column = match (*has_a, *has_b) {
            (false, false) => return 0,
            (true, false) => 0,
            (false, true) => 1,
            (true, true) => match a.cmp(&b) {
                core::cmp::Ordering::Less => 0,
                core::cmp::Ordering::Greater => 1,
                core::cmp::Ordering::Equal => 2,
            },
        };
        if shown[column] {
            // one tab for each column shown to the left
            for _ in shown[..column].iter().filter(|&&s| s) {
                run.print(b"\t");
            }
            run.print(if column == 1 { &b } else { &a });
            run.print(b"\n");
        }
        if column != 1 {
            more[0] = first.next(&mut a);
        }
        if column != 0 {
            more[1] = second.next(&mut b);
        }
    }
    1
}

/// The delimiters of `-d`: `\t`, `\n`, `\\` and `\0` (nothing) are understood.
fn delimiters(text: &str) -> Vec<Option<char>> {
    let mut out = Vec::new();
    let mut chars = text.chars();
    while let Some(c) = chars.next() {
        out.push(match c {
            '\\' => match chars.next() {
                Some('t') => Some('\t'),
                Some('n') => Some('\n'),
                Some('0') => None,
                other => other,
            },
            c => Some(c),
        });
    }
    out
}

/// `paste [-s] [-d list] file...`
pub fn paste(run: &mut Run, args: &[String]) -> i32 {
    let Ok(options) = args::parse(args, "s", "d") else { return usage(run, "paste [-s] [-d list] file...") };
    let list = delimiters(options.value('d').unwrap_or("\t"));
    if list.is_empty() {
        return usage(run, "paste [-s] [-d list] file...");
    }
    let put = |run: &mut Run, i: usize| {
        if let Some(c) = list[i % list.len()] {
            run.print(c.encode_utf8(&mut [0; 4]).as_bytes());
        }
    };
    let files = or_stdin(&options.operands);
    let mut line = Vec::new();
    let mut status = 0;
    if options.has('s') {
        for file in &files {
            let Some(mut input) = open_lines(run, file) else {
                status = 1;
                continue;
            };
            let mut i = 0;
            while input.next(&mut line).unwrap_or(false) {
                if i > 0 {
                    put(run, i - 1);
                }
                run.print(&line);
                i += 1;
            }
            run.print(b"\n");
        }
        return status;
    }
    // several `-` share the standard input, a line each in turn
    let mut inputs: Vec<Lines> = Vec::new();
    let mut source: Vec<usize> = Vec::new();
    let mut stdin = None;
    for file in &files {
        if file == "-" {
            if let Some(i) = stdin {
                source.push(i);
                continue;
            }
        }
        match open_lines(run, file) {
            Some(input) => {
                if file == "-" {
                    stdin = Some(inputs.len());
                }
                source.push(inputs.len());
                inputs.push(input);
            }
            None => return 1,
        }
    }
    while !run.write_failed {
        let mut row = Vec::new();
        let mut any = false;
        for from in &source {
            let got = inputs[*from].next(&mut line).unwrap_or(false);
            any |= got;
            row.push(if got { line.clone() } else { Vec::new() });
        }
        if !any {
            break;
        }
        for (i, field) in row.iter().enumerate() {
            if i > 0 {
                put(run, i - 1);
            }
            run.print(field);
        }
        run.print(b"\n");
    }
    0
}

/// "10", "4k", "2m": a count, k and m for 1024 and 1024 * 1024.
fn count(text: &str) -> Option<u64> {
    let (digits, unit) = match text.as_bytes().last()? {
        b'k' | b'K' => (&text[..text.len() - 1], 1024),
        b'm' | b'M' => (&text[..text.len() - 1], 1024 * 1024),
        _ => (text, 1),
    };
    digits.parse::<u64>().ok()?.checked_mul(unit).filter(|&n| n > 0)
}

/// `split [-l lines | -b bytes] [-a length] [file [prefix]]`
pub fn split(run: &mut Run, args: &[String]) -> i32 {
    const USAGE: &str = "split [-l lines | -b bytes[k|m]] [-a length] [file [prefix]]";
    let options = match args::parse(args, "", "lba") {
        Ok(o) if o.operands.len() <= 2 => o,
        _ => return usage(run, USAGE),
    };
    let by_bytes = options.has('b');
    let Some(limit) = options.value(if by_bytes { 'b' } else { 'l' }).map_or(Some(1000), count) else {
        return usage(run, USAGE);
    };
    let Some(letters) = options.value('a').map_or(Some(2), |v| v.parse::<u32>().ok().filter(|n| (1..=6).contains(n)))
    else {
        return usage(run, USAGE);
    };
    let file = options.operands.first().map_or("-", String::as_str).to_string();
    let prefix = options.operands.get(1).cloned().unwrap_or_else(|| "x".into());
    let mut input = match run.input(&file) {
        Ok(s) => s,
        Err(e) => {
            run.warn(&format!("{file}: {}", e.0));
            return 1;
        }
    };
    let mut pieces = 0u32;
    let mut output: Option<alloc::boxed::Box<dyn Stream>> = None;
    let mut used = 0u64; // bytes or lines in the current piece
    let mut chunk = alloc::vec![0u8; 32 * 1024];
    loop {
        let n = match input.read(&mut chunk) {
            Ok(0) => return 0,
            Ok(n) => n,
            Err(e) => {
                run.warn(&format!("{file}: {}", e.0));
                return 1;
            }
        };
        let mut rest = &chunk[..n];
        while !rest.is_empty() {
            if output.is_none() {
                if pieces >= 26u32.pow(letters) {
                    run.warn("too many pieces; use -a");
                    return 1;
                }
                let mut suffix = alloc::vec![0u8; letters as usize];
                let mut v = pieces;
                for c in suffix.iter_mut().rev() {
                    *c = b'a' + (v % 26) as u8;
                    v /= 26;
                }
                let name = format!("{prefix}{}", String::from_utf8_lossy(&suffix));
                output = match run.sys.create(&name) {
                    Ok(f) => Some(f),
                    Err(e) => {
                        run.warn(&format!("{name}: {}", e.0));
                        return 1;
                    }
                };
                pieces += 1;
                used = 0;
            }
            // how much of what is here still belongs to this piece
            let mut take = 0;
            if by_bytes {
                take = rest.len().min((limit - used).min(usize::MAX as u64) as usize);
                used += take as u64;
            } else {
                while take < rest.len() && used < limit {
                    match rest[take..].iter().position(|&b| b == b'\n') {
                        Some(i) => {
                            take += i + 1;
                            used += 1;
                        }
                        None => take = rest.len(),
                    }
                }
            }
            if let Some(out) = output.as_mut() {
                if let Err(e) = out.write_all(&rest[..take]) {
                    run.warn(&e.0);
                    return 1;
                }
            }
            rest = &rest[take..];
            if used >= limit {
                output = None;
            }
        }
    }
}

/// How od shows a group of bytes: its size, and the text of its value.
#[derive(Clone, Copy)]
enum Format {
    Octal(usize),
    Hex(usize),
    Signed(usize),
    Unsigned(usize),
    Character,
}

fn format_of(text: &str) -> Option<Format> {
    if text == "c" {
        return Some(Format::Character);
    }
    let size = match &text[text.len().min(1)..] {
        "" => 4,
        "1" => 1,
        "2" => 2,
        "4" => 4,
        _ => return None,
    };
    Some(match text.as_bytes().first()? {
        b'o' => Format::Octal(size),
        b'x' => Format::Hex(size),
        b'd' => Format::Signed(size),
        b'u' => Format::Unsigned(size),
        _ => return None,
    })
}

impl Format {
    fn size(self) -> usize {
        match self {
            Format::Octal(n) | Format::Hex(n) | Format::Signed(n) | Format::Unsigned(n) => n,
            Format::Character => 1,
        }
    }

    /// Characters of one value, the blank in front included.
    fn width(self) -> usize {
        match self {
            Format::Octal(n) => [4, 7, 0, 12][n - 1],
            Format::Hex(n) => 2 * n + 1,
            Format::Signed(n) => [5, 7, 0, 12][n - 1],
            Format::Unsigned(n) => [4, 6, 0, 11][n - 1],
            Format::Character => 4,
        }
    }

    fn show(self, bytes: &[u8]) -> String {
        let mut padded = [0u8; 4];
        padded[..bytes.len()].copy_from_slice(bytes);
        let value = u32::from_le_bytes(padded);
        let text = match self {
            Format::Octal(n) => format!("{value:0w$o}", w = [3, 6, 0, 11][n - 1]),
            Format::Hex(n) => format!("{value:0w$x}", w = 2 * n),
            Format::Unsigned(_) => format!("{value}"),
            Format::Signed(n) => {
                let shift = 32 - 8 * n as u32;
                format!("{}", ((value << shift) as i32) >> shift)
            }
            Format::Character => match bytes[0] {
                0 => "\\0".into(),
                7 => "\\a".into(),
                8 => "\\b".into(),
                9 => "\\t".into(),
                10 => "\\n".into(),
                11 => "\\v".into(),
                12 => "\\f".into(),
                13 => "\\r".into(),
                c @ 32..=126 => (c as char).to_string(),
                c => format!("{c:03o}"),
            },
        };
        format!("{text:>w$}", w = self.width())
    }
}

/// `od [-bcdox] [-t type] [-A d|o|x|n] [-N bytes] [-j skip] [-v] [file...]`
pub fn od(run: &mut Run, args: &[String]) -> i32 {
    const USAGE: &str = "od [-bcdox] [-t o1|x1|x2|u1|d2|c...] [-A d|o|x|n] [-N bytes] [-j skip] [-v] [file...]";
    let Ok(options) = args::parse(args, "bcdoxv", "tANj") else { return usage(run, USAGE) };
    let mut formats = Vec::new();
    for (flag, value) in &options.flags {
        let text = match flag {
            'b' => "o1",
            'c' => "c",
            'd' => "u2",
            'o' => "o2",
            'x' => "x2",
            't' => value,
            _ => continue,
        };
        match format_of(text) {
            Some(f) => formats.push(f),
            None => return usage(run, USAGE),
        }
    }
    if formats.is_empty() {
        formats.push(Format::Octal(2));
    }
    let radix = options.value('A').unwrap_or("o");
    if !["d", "o", "x", "n"].contains(&radix) {
        return usage(run, USAGE);
    }
    let parse = |flag| options.value(flag).map(count_or_zero);
    let (limit, mut skip) = match (parse('N'), parse('j')) {
        (Some(None), _) | (_, Some(None)) => return usage(run, USAGE),
        (n, j) => (n.flatten().unwrap_or(u64::MAX), j.flatten().unwrap_or(0)),
    };
    let address = |at: u64| match radix {
        "d" => format!("{at:07}"),
        "o" => format!("{at:07o}"),
        "x" => format!("{at:06x}"),
        _ => String::new(),
    };
    let (mut at, mut left, mut status) = (0u64, limit, 0);
    let mut row: Vec<u8> = Vec::new();
    let mut before: Vec<u8> = Vec::new();
    let mut starred = false;
    let mut emit = |run: &mut Run, at: u64, row: &[u8]| {
        if !options.has('v') && row.len() == 16 && before == row {
            if !starred {
                run.print(b"*\n");
                starred = true;
            }
            return;
        }
        starred = false;
        before = row.to_vec();
        for (i, f) in formats.iter().enumerate() {
            let head = if i == 0 { address(at) } else { " ".repeat(address(at).len()) };
            run.print(head.as_bytes());
            for group in row.chunks(f.size()) {
                run.print(f.show(group).as_bytes());
            }
            run.print(b"\n");
        }
    };
    let mut chunk = alloc::vec![0u8; 32 * 1024];
    for file in &or_stdin(&options.operands) {
        let mut input = match run.input(file) {
            Ok(s) => s,
            Err(e) => {
                run.warn(&format!("{file}: {}", e.0));
                status = 1;
                continue;
            }
        };
        while left > 0 && !run.write_failed {
            let n = match input.read(&mut chunk) {
                Ok(0) => break,
                Ok(n) => n,
                Err(e) => {
                    run.warn(&format!("{file}: {}", e.0));
                    status = 1;
                    break;
                }
            };
            let skipped = skip.min(n as u64);
            skip -= skipped;
            at += skipped;
            for &b in &chunk[skipped as usize..n] {
                if left == 0 {
                    break;
                }
                left -= 1;
                row.push(b);
                if row.len() == 16 {
                    emit(run, at, &row);
                    at += 16;
                    row.clear();
                }
            }
        }
    }
    if !row.is_empty() {
        emit(run, at, &row);
        at += row.len() as u64;
    }
    if radix != "n" {
        run.print(format!("{}\n", address(at)).as_bytes());
    }
    status
}

fn count_or_zero(text: &str) -> Option<u64> {
    if text == "0" {
        Some(0)
    } else {
        count(text)
    }
}
