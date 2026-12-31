//! diff: the shortest list of line changes (Myers' algorithm in the form that needs memory only for the two
//! files), written in the normal or the unified format.

use crate::{args, Run};
use alloc::collections::BTreeMap;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// Edit steps tried for one stretch before it is given up and shown as replaced: it bounds the time on two
/// files that have little in common (their lines are then not paired as well as they could be).
const MAX_COST: usize = 4000;

/// A file as lines, each with its line end.
pub(crate) fn lines(data: &[u8]) -> Vec<&[u8]> {
    data.split_inclusive(|&b| b == b'\n').collect()
}

struct Compare {
    /// Lines as numbers: equal lines have equal numbers.
    a: Vec<u32>,
    b: Vec<u32>,
    removed: Vec<bool>,
    added: Vec<bool>,
    forward: Vec<usize>,
    backward: Vec<usize>,
}

impl Compare {
    /// The middle of a shortest way from the start to the end of the two stretches: (x, y) on it, or `None`
    /// when that costs more than MAX_COST.
    fn middle(&mut self, a0: usize, a1: usize, b0: usize, b1: usize) -> Option<(usize, usize)> {
        let (n, m) = ((a1 - a0) as isize, (b1 - b0) as isize);
        let delta = n - m;
        let max = (((n + m + 1) / 2) as usize).min(MAX_COST) as isize;
        let at = |k: isize| (k + max + 1) as usize;
        self.forward.clear();
        self.forward.resize(2 * max as usize + 3, 0);
        self.backward.clear();
        self.backward.resize(2 * max as usize + 3, 0);
        for d in 0..=max {
            for k in (-d..=d).step_by(2) {
                let down = k == -d || (k != d && self.forward[at(k - 1)] < self.forward[at(k + 1)]);
                let mut x = if down { self.forward[at(k + 1)] as isize } else { self.forward[at(k - 1)] as isize + 1 };
                let mut y = x - k;
                while x < n && y < m && self.a[a0 + x as usize] == self.b[b0 + y as usize] {
                    x += 1;
                    y += 1;
                }
                self.forward[at(k)] = x as usize;
                let other = delta - k;
                if delta % 2 != 0 && other.abs() < d && x + self.backward[at(other)] as isize >= n && y >= 0 && x <= n && y <= m
                {
                    return Some((a0 + x as usize, b0 + y as usize));
                }
            }
            for k in (-d..=d).step_by(2) {
                // the same from the end: x counts lines of a taken from its end
                let down = k == -d || (k != d && self.backward[at(k - 1)] < self.backward[at(k + 1)]);
                let mut x = if down { self.backward[at(k + 1)] as isize } else { self.backward[at(k - 1)] as isize + 1 };
                let mut y = x - k;
                while x < n && y < m && self.a[a1 - 1 - x as usize] == self.b[b1 - 1 - y as usize] {
                    x += 1;
                    y += 1;
                }
                self.backward[at(k)] = x as usize;
                let other = delta - k;
                if delta % 2 == 0 && other.abs() <= d && x + self.forward[at(other)] as isize >= n && x <= n && y <= m && y >= 0
                {
                    return Some((a1 - x as usize, b1 - y as usize));
                }
            }
        }
        None
    }

    fn solve(&mut self, mut a0: usize, mut a1: usize, mut b0: usize, mut b1: usize) {
        loop {
            while a0 < a1 && b0 < b1 && self.a[a0] == self.b[b0] {
                a0 += 1;
                b0 += 1;
            }
            while a0 < a1 && b0 < b1 && self.a[a1 - 1] == self.b[b1 - 1] {
                a1 -= 1;
                b1 -= 1;
            }
            if a0 == a1 || b0 == b1 {
                break;
            }
            match self.middle(a0, a1, b0, b1) {
                Some((x, y)) if (x, y) != (a0, b0) && (x, y) != (a1, b1) => {
                    // recurse into the smaller part and loop on the larger: the depth stays logarithmic
                    if (x - a0) + (y - b0) < (a1 - x) + (b1 - y) {
                        self.solve(a0, x, b0, y);
                        (a0, b0) = (x, y);
                    } else {
                        self.solve(x, a1, y, b1);
                        (a1, b1) = (x, y);
                    }
                }
                _ => break,
            }
        }
        for i in a0..a1 {
            self.removed[i] = true;
        }
        for j in b0..b1 {
            self.added[j] = true;
        }
    }
}

/// Lines `a.0..a.1` of the old file became lines `b.0..b.1` of the new one (from 0, end excluded).
#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) struct Change {
    pub a: (usize, usize),
    pub b: (usize, usize),
}

/// The changes that turn the lines `a` into `b`; `key` says what of a line counts.
pub(crate) fn changes(a: &[&[u8]], b: &[&[u8]], key: impl Fn(&[u8]) -> Vec<u8>) -> Vec<Change> {
    let mut ids: BTreeMap<Vec<u8>, u32> = BTreeMap::new();
    let mut number = |line: &&[u8]| {
        let next = ids.len() as u32;
        *ids.entry(key(line)).or_insert(next)
    };
    let mut c = Compare {
        a: a.iter().map(&mut number).collect(),
        b: b.iter().map(&mut number).collect(),
        removed: alloc::vec![false; a.len()],
        added: alloc::vec![false; b.len()],
        forward: Vec::new(),
        backward: Vec::new(),
    };
    c.solve(0, a.len(), 0, b.len());
    let mut out = Vec::new();
    let (mut i, mut j) = (0, 0);
    while i < a.len() || j < b.len() {
        if (i < a.len() && c.removed[i]) || (j < b.len() && c.added[j]) {
            let start = (i, j);
            while i < a.len() && c.removed[i] {
                i += 1;
            }
            while j < b.len() && c.added[j] {
                j += 1;
            }
            out.push(Change { a: (start.0, i), b: (start.1, j) });
        } else {
            i += 1;
            j += 1;
        }
    }
    out
}

fn put_line(run: &mut Run, mark: &str, line: &[u8]) {
    run.print(mark.as_bytes());
    run.print(line);
    if !line.ends_with(b"\n") {
        run.print(b"\n\\ No newline at end of file\n");
    }
}

/// `3` or `3,7`; an empty range names the line before it.
fn normal_range(from: usize, to: usize) -> String {
    if to <= from + 1 {
        format!("{}", if to == from { from } else { from + 1 })
    } else {
        format!("{},{to}", from + 1)
    }
}

fn normal(run: &mut Run, a: &[&[u8]], b: &[&[u8]], list: &[Change]) {
    for c in list {
        let kind = if c.a.0 == c.a.1 { 'a' } else if c.b.0 == c.b.1 { 'd' } else { 'c' };
        run.print(format!("{}{kind}{}\n", normal_range(c.a.0, c.a.1), normal_range(c.b.0, c.b.1)).as_bytes());
        for line in &a[c.a.0..c.a.1] {
            put_line(run, "< ", line);
        }
        if kind == 'c' {
            run.print(b"---\n");
        }
        for line in &b[c.b.0..c.b.1] {
            put_line(run, "> ", line);
        }
    }
}

fn unified_range(from: usize, to: usize) -> String {
    match to - from {
        0 => format!("{from},0"),
        1 => format!("{}", from + 1),
        n => format!("{},{n}", from + 1),
    }
}

fn unified(run: &mut Run, a: &[&[u8]], b: &[&[u8]], list: &[Change], context: usize) {
    let mut i = 0;
    while i < list.len() {
        // changes whose context would touch go into one hunk
        let mut last = i;
        while last + 1 < list.len() && list[last + 1].a.0 - list[last].a.1 <= 2 * context {
            last += 1;
        }
        let before = list[i].a.0.min(list[i].b.0).min(context);
        let after = (a.len() - list[last].a.1).min(b.len() - list[last].b.1).min(context);
        let (a0, a1) = (list[i].a.0 - before, list[last].a.1 + after);
        let (b0, b1) = (list[i].b.0 - before, list[last].b.1 + after);
        run.print(format!("@@ -{} +{} @@\n", unified_range(a0, a1), unified_range(b0, b1)).as_bytes());
        let mut at = a0;
        for c in &list[i..=last] {
            for line in &a[at..c.a.0] {
                put_line(run, " ", line);
            }
            for line in &a[c.a.0..c.a.1] {
                put_line(run, "-", line);
            }
            for line in &b[c.b.0..c.b.1] {
                put_line(run, "+", line);
            }
            at = c.a.1;
        }
        for line in &a[at..a1] {
            put_line(run, " ", line);
        }
        i = last + 1;
    }
}

/// `diff [-u] [-U n] [-q] [-i] [-w] [-b] [-N] file1 file2`: 0 the same, 1 different, 2 trouble.
pub fn diff(run: &mut Run, args: &[String]) -> i32 {
    let options = match args::parse(args, "uqiwbNa", "U") {
        Ok(o) if o.operands.len() == 2 => o,
        Ok(_) => {
            run.warn("usage: diff [-u] [-U n] [-qiwbN] file1 file2");
            return 2;
        }
        Err(e) => {
            run.warn(&e);
            return 2;
        }
    };
    let context = match options.value('U').map(str::parse::<usize>) {
        Some(Ok(n)) => Some(n),
        Some(Err(_)) => {
            run.warn("-U takes a number");
            return 2;
        }
        None => options.has('u').then_some(3),
    };
    let mut names = [options.operands[0].clone(), options.operands[1].clone()];
    // a directory and a file: the file of that name in the directory
    for i in 0..2 {
        let other = names[1 - i].clone();
        if names[i] != "-" && run.sys.stat(&names[i]).is_ok_and(|m| m.is_some_and(|m| m.is_dir)) {
            let base = other.rsplit('/').next().unwrap_or("");
            names[i] = format!("{}/{base}", names[i].trim_end_matches('/'));
        }
    }
    let mut data = Vec::new();
    for name in &names {
        let missing = options.has('N') && name != "-" && run.sys.stat(name).is_ok_and(|m| m.is_none());
        match if missing { Ok(Vec::new()) } else { run.read_all(name) } {
            Ok(d) => data.push(d),
            Err(e) => {
                run.warn(&format!("{name}: {}", e.0));
                return 2;
            }
        }
    }
    if data[0] == data[1] {
        return 0;
    }
    let binary = !options.has('a') && data.iter().any(|d| d.iter().take(32 * 1024).any(|&b| b == 0));
    if binary {
        run.print(format!("Binary files {} and {} differ\n", names[0], names[1]).as_bytes());
        return 1;
    }
    let key = |line: &[u8]| -> Vec<u8> {
        let mut out: Vec<u8> = line.to_vec();
        if options.has('i') {
            out.make_ascii_lowercase();
        }
        if options.has('w') {
            out.retain(|b| !b.is_ascii_whitespace());
        } else if options.has('b') {
            // runs of blanks count as one, blanks at the end as none
            let mut squeezed = Vec::new();
            for word in out.split(|b| b.is_ascii_whitespace()).filter(|w| !w.is_empty()) {
                squeezed.push(b' ');
                squeezed.extend_from_slice(word);
            }
            if !out.first().is_some_and(|b| b.is_ascii_whitespace()) && !squeezed.is_empty() {
                squeezed.remove(0);
            }
            out = squeezed;
        }
        out
    };
    let (a, b) = (lines(&data[0]), lines(&data[1]));
    let list = changes(&a, &b, key);
    if list.is_empty() {
        return 0;
    }
    if options.has('q') {
        run.print(format!("Files {} and {} differ\n", names[0], names[1]).as_bytes());
    } else if let Some(context) = context {
        run.print(format!("--- {}\n+++ {}\n", names[0], names[1]).as_bytes());
        unified(run, &a, &b, &list, context);
    } else {
        normal(run, &a, &b, &list);
    }
    1
}
