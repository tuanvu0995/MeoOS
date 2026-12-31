//! File > Print: the text of the tab in front, through the shared Print dialog (printkit). Plain text only, as
//! stored: no colors and no line numbers unless the user turns them on in the dialog. The text is not copied;
//! a line is found by walking from the one that was asked for last.

use super::*;
use printkit::text::{Lines, Options, Run};

/// The open document as lines.
struct Printed<'a> {
    name: &'a str,
    folder: String,
    text: &'a str,
    count: usize,
    /// A line and the byte it starts at, from where the next one is looked for.
    at: (usize, usize),
    current: usize,
    selection: Option<(usize, usize)>,
}

/// The line breaks in `text`.
fn breaks(text: &[u8]) -> usize {
    text.iter().filter(|&&b| b == b'\n').count()
}

impl<'a> Printed<'a> {
    fn new(name: &'a str, folder: String, ed: &'a Editor) -> Printed<'a> {
        let text = ed.text.as_str();
        let line_of = |pos: usize| breaks(&text.as_bytes()[..pos.min(text.len())]);
        // the break at the end of the file does not start a line to print
        let ending = usize::from(text.ends_with('\n'));
        Printed {
            name,
            folder,
            text,
            count: (breaks(text.as_bytes()) + 1 - ending).max(1),
            at: (0, 0),
            current: line_of(ed.cursor.pos),
            // a selection that ends at the start of a line does not take that line
            selection: ed.cursor.selection().map(|(a, b)| (line_of(a), line_of(b - 1))),
        }
    }

    /// The byte where line `index` starts; the end of the text for a line that is not there.
    fn start_of(&mut self, index: usize) -> usize {
        let bytes = self.text.as_bytes();
        let (mut line, mut pos) = if index < self.at.0 / 2 { (0, 0) } else { self.at };
        while line < index {
            match bytes[pos..].iter().position(|&b| b == b'\n') {
                Some(n) => pos += n + 1,
                None => return bytes.len(),
            }
            line += 1;
        }
        while line > index {
            // `pos` follows the break that ends the line before: look for the break before that one
            pos = bytes[..pos - 1].iter().rposition(|&b| b == b'\n').map_or(0, |n| n + 1);
            line -= 1;
        }
        self.at = (line, pos);
        pos
    }
}

impl Lines for Printed<'_> {
    fn name(&self) -> &str {
        self.name
    }

    fn folder(&self) -> String {
        self.folder.clone()
    }

    fn count(&self) -> usize {
        self.count
    }

    fn line(&mut self, index: usize, out: &mut String, _: &mut Vec<Run>) {
        let start = self.start_of(index);
        let line = self.text[start..].split('\n').next().unwrap_or("");
        out.push_str(line.trim_end_matches('\r'));
    }

    fn current(&self) -> usize {
        self.current
    }

    fn selection(&self) -> Option<(usize, usize)> {
        self.selection
    }
}

impl Doc {
    /// Show the Print dialog over the window; returns when it is closed.
    pub(super) fn print(&mut self, ui: &mut Ui) {
        let name = if self.path.is_empty() { "Untitled" } else { fs::file_name(&self.path) };
        let folder = if self.path.is_empty() { String::new() } else { fs::parent(&self.path) };
        let mut lines = Printed::new(name, folder, &self.ed);
        printkit::dialog::print_text(ui, "Editor", &mut lines, Options::default());
        ui.request_frame();
    }
}
