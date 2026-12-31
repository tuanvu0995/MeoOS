//! Line endings of a text file. An editor works on "\n"; the file keeps the endings it came with.
//! Pure code: tested on the host by tools/test-input.sh.
use alloc::string::String;
use alloc::vec::Vec;

/// The size of the buffer converted text goes through.
const CHUNK: usize = 32 * 1024;

/// How the lines of a file end.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Eol {
    /// "\n" (also a new document).
    Lf,
    /// Every line ends in "\r\n": edited as "\n", written back as "\r\n".
    Crlf,
    /// Both kinds in one file: the text is left exactly as it is.
    Mixed,
}

impl Eol {
    /// The line endings of `text`.
    pub fn detect(text: &str) -> Eol {
        let (lf, crlf) = (text.matches('\n').count(), text.matches("\r\n").count());
        if crlf == 0 {
            Eol::Lf
        } else if crlf == lf {
            Eol::Crlf
        } else {
            Eol::Mixed
        }
    }

    /// The short name shown in a status bar.
    pub fn name(self) -> &'static str {
        match self {
            Eol::Lf => "LF",
            Eol::Crlf => "CRLF",
            Eol::Mixed => "Mixed",
        }
    }

    /// The text of a file with these endings as an editor holds it.
    pub fn to_editor(self, file_text: String) -> String {
        if self != Eol::Crlf {
            return file_text;
        }
        // in place: the CR of every CR LF is left out
        let mut bytes = file_text.into_bytes();
        let mut kept = 0;
        for i in 0..bytes.len() {
            if bytes[i] != b'\r' || bytes.get(i + 1) != Some(&b'\n') {
                bytes[kept] = bytes[i];
                kept += 1;
            }
        }
        bytes.truncate(kept);
        // only CR bytes were removed, so it is still UTF-8
        String::from_utf8(bytes).unwrap_or_default()
    }

    /// Hand an editor's text to `sink` as it is written to a file with these endings, without a second copy
    /// of the whole: converted text goes through a small buffer. Returns the bytes handed over.
    pub fn write_to<E>(self, editor_text: &str, mut sink: impl FnMut(&[u8]) -> Result<(), E>) -> Result<usize, E> {
        if self != Eol::Crlf {
            sink(editor_text.as_bytes())?;
            return Ok(editor_text.len());
        }
        let mut buf = Vec::with_capacity(CHUNK);
        let mut total = 0;
        for line in editor_text.as_bytes().split_inclusive(|&b| b == b'\n') {
            let (text, end): (&[u8], &[u8]) = match line.strip_suffix(b"\n") {
                Some(t) => (t, b"\r\n"),
                None => (line, b""),
            };
            for mut piece in [text, end] {
                while !piece.is_empty() {
                    let n = piece.len().min(CHUNK - buf.len());
                    buf.extend_from_slice(&piece[..n]);
                    piece = &piece[n..];
                    if buf.len() == CHUNK {
                        sink(&buf)?;
                        total += buf.len();
                        buf.clear();
                    }
                }
            }
        }
        sink(&buf)?;
        Ok(total + buf.len())
    }
}
