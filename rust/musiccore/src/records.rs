//! The one format of all state files: UTF-8 text, a line per record, fields parted by tabs. The first line names
//! the kind and version, the last is `\end` and the number of records, so that a file cut short is noticed.
//! Tab, newline, carriage return and backslash inside a field are written as `\t`, `\n`, `\r` and `\\`.
use alloc::borrow::Cow;
use alloc::string::String;
use core::fmt::{Display, Write};

pub struct Writer {
    out: String,
    records: usize,
    start_of_line: bool,
}

impl Writer {
    pub fn new(kind: &str) -> Writer {
        let mut out = String::from(kind);
        out.push('\n');
        Writer {
            out,
            records: 0,
            start_of_line: true,
        }
    }

    fn separate(&mut self) {
        if !self.start_of_line {
            self.out.push('\t');
        }
        self.start_of_line = false;
    }

    pub fn text(&mut self, field: &str) -> &mut Writer {
        self.separate();
        for c in field.chars() {
            match c {
                '\t' => self.out.push_str("\\t"),
                '\n' => self.out.push_str("\\n"),
                '\r' => self.out.push_str("\\r"),
                '\\' => self.out.push_str("\\\\"),
                c => self.out.push(c),
            }
        }
        self
    }

    pub fn number(&mut self, field: impl Display) -> &mut Writer {
        self.separate();
        // writing to a String cannot fail
        let _ = write!(self.out, "{field}");
        self
    }

    pub fn end_record(&mut self) {
        self.out.push('\n');
        self.start_of_line = true;
        self.records += 1;
    }

    pub fn finish(mut self) -> String {
        let _ = writeln!(self.out, "\\end\t{}", self.records);
        self.out
    }
}

pub struct Fields<'a>(core::str::Split<'a, char>);

impl<'a> Fields<'a> {
    /// The next field, empty when the line has no more.
    pub fn text(&mut self) -> Cow<'a, str> {
        let raw = self.0.next().unwrap_or("");
        if !raw.contains('\\') {
            return Cow::Borrowed(raw);
        }
        let mut out = String::with_capacity(raw.len());
        let mut chars = raw.chars();
        while let Some(c) = chars.next() {
            match c {
                '\\' => match chars.next() {
                    Some('t') => out.push('\t'),
                    Some('n') => out.push('\n'),
                    Some('r') => out.push('\r'),
                    Some(c) => out.push(c),
                    None => {}
                },
                c => out.push(c),
            }
        }
        Cow::Owned(out)
    }

    /// The next field as a number, 0 when it is none.
    pub fn number<T: core::str::FromStr + Default>(&mut self) -> T {
        self.0.next().and_then(|f| f.parse().ok()).unwrap_or_default()
    }
}

/// Calls `each` for every record. Returns false when the file is of another kind or not complete; the records
/// that were there have been passed on.
pub fn read(data: &[u8], kind: &str, mut each: impl FnMut(Fields)) -> bool {
    let mut lines = data.split(|&b| b == b'\n');
    if lines.next() != Some(kind.as_bytes()) {
        return false;
    }
    let mut records = 0usize;
    for line in lines {
        // a line that is not UTF-8 is damaged: skip it, and the count at the end will not fit
        let Ok(line) = core::str::from_utf8(line) else { continue };
        if let Some(count) = line.strip_prefix("\\end\t") {
            return count.parse() == Ok(records);
        }
        if !line.is_empty() {
            each(Fields(line.split('\t')));
            records += 1;
        }
    }
    false
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::vec::Vec;

    #[test]
    fn there_and_back() {
        let mut w = Writer::new("test 1");
        w.text("a\tb\\n\r\n").number(7).text("").end_record();
        w.text("end").number(-1).end_record();
        let file = w.finish();
        let mut got = Vec::new();
        assert!(read(file.as_bytes(), "test 1", |mut f| got
            .push((f.text().into_owned(), f.number::<i32>()))));
        assert_eq!(got, [("a\tb\\n\r\n".into(), 7), ("end".into(), -1)]);
        assert!(!read(file.as_bytes(), "test 2", |_| panic!()));
        assert!(!read(&file.as_bytes()[..file.len() - 6], "test 1", |_| {}));
    }
}
