//! Plain text on paper. An app gives its lines as [`Lines`], one at a time; this module expands tabs, wraps,
//! breaks into pages and draws a page, as pixels for the preview and as real text for the PDF file.
//!
//! The font is of fixed width, so every place on a page follows from a column and a row. Nothing of the text is
//! kept but where each page starts.

use crate::compose::{self, Marks, Sheet};
use crate::pdf::{Embedded, Writer};
use crate::setup::{Setup, BAND};
use crate::ttf::Font;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::fmt::Write as _;
use miniz_oxide::deflate::compress_to_vec_zlib;

/// The font of the file, compressed (tools/genprintfont.py).
static FONT: &[u8] = include_bytes!("../../../third_party/fonts/JetBrainsMono-Regular-print.ttf.z");
/// The most pages of text in one file, as many as the PDF viewer opens.
pub const MAX_PAGES: usize = 4096;
/// The most columns of one line; the rest is left out and a mark says so.
const MAX_LINE: usize = 1 << 20;
const CUT: &str = " [line cut]";
/// The colour of line numbers.
const NUMBER: u32 = 0x008C_8C8C;
/// The width of the font's characters and the height of a row, in thousandths of its size.
const ADVANCE: i64 = 600;
const LEADING: i64 = 1300;
/// From the top of a row down to the line the letters stand on.
const BASELINE: i64 = 1000;
const COMPRESSION: u8 = 6;

/// A stretch of a line in one colour: bytes `start..end` of the line, 0x00RRGGBB. What no run covers is black.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Run {
    pub start: usize,
    pub end: usize,
    pub color: u32,
}

/// The lines of a text, as an app gives them to the dialog.
pub trait Lines {
    /// The file's name, for the header and the suggested name of the PDF file.
    fn name(&self) -> &str;
    /// The folder of the file, where "Save as" starts; empty for the user's documents.
    fn folder(&self) -> String {
        String::new()
    }
    /// The number of lines.
    fn count(&self) -> usize;
    /// Append line `index`, without its line break, to `out`, and its colours to `runs`. Both arrive empty.
    fn line(&mut self, index: usize, out: &mut String, runs: &mut Vec<Run>);
    /// The line the user is at, for "Current page".
    fn current(&self) -> usize {
        0
    }
    /// The first and last of the selected lines, when lines are selected.
    fn selection(&self) -> Option<(usize, usize)> {
        None
    }
}

/// How an app's text is to be printed. The dialog lets the user change the line numbers.
#[derive(Clone, Copy, Default)]
pub struct Options {
    pub line_numbers: bool,
    /// Columns from one tab stop to the next; 0 counts as 4.
    pub tab_width: usize,
    /// The first line is a title and is drawn heavier.
    pub bold_first: bool,
}

/// One character of a line and its colour.
type Cell = (char, u32);

/// A combining mark stands on the character before it and takes no column.
fn combining(c: char) -> bool {
    matches!(c, '\u{300}'..='\u{36f}')
}

/// The characters of a line with tabs expanded and control characters as spaces.
fn expand(line: &str, runs: &mut [Run], tab: usize, out: &mut Vec<Cell>) {
    runs.sort_unstable_by_key(|r| r.start);
    out.clear();
    let (mut run, mut column) = (0, 0);
    for (at, c) in line.char_indices() {
        if column >= MAX_LINE {
            out.extend(CUT.chars().map(|c| (c, NUMBER)));
            return;
        }
        while runs.get(run).is_some_and(|r| r.end <= at) {
            run += 1;
        }
        let color = runs.get(run).filter(|r| r.start <= at).map_or(0, |r| r.color & 0x00FF_FFFF);
        if c == '\t' {
            let spaces = tab - column % tab;
            out.extend(core::iter::repeat_n((' ', color), spaces));
            column += spaces;
        } else {
            out.push((if c.is_control() { ' ' } else { c }, color));
            column += usize::from(!combining(c));
        }
    }
}

/// Where the next row of `cells` ends when it starts at `from`: after the last space that fits in `columns`,
/// else at the column itself.
fn row_end(cells: &[Cell], from: usize, columns: usize) -> usize {
    let (mut used, mut space) = (0, None);
    for (i, &(c, _)) in cells.iter().enumerate().skip(from) {
        if !combining(c) {
            if used == columns {
                // a space that follows the last column ends the row there
                return if c == ' ' { i + 1 } else { space.unwrap_or(i) };
            }
            used += 1;
        }
        if c == ' ' {
            space = Some(i + 1);
        }
    }
    cells.len()
}

/// The rows a line takes: at least one.
fn rows(cells: &[Cell], columns: usize) -> impl Iterator<Item = (usize, usize)> + '_ {
    let mut from = Some(0);
    core::iter::from_fn(move || {
        let start = from?;
        let end = row_end(cells, start, columns);
        from = (end < cells.len()).then_some(end);
        Some((start, end))
    })
}

/// Where text stands on the paper. Lengths are in hundredths of a point.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Grid {
    left: i64,
    top: i64,
    advance: i64,
    height: i64,
    /// Columns in front of the text, for the line numbers.
    gutter: usize,
    pub columns: usize,
    pub rows: usize,
}

/// The grid of `setup` for a text whose last line has the number `last`.
pub fn grid(setup: &Setup, last: usize) -> Grid {
    let (sw, sh) = setup.sheet();
    let [top, bottom, left, right] = setup.margin();
    let size = i64::from(setup.font) * 100;
    let (advance, height) = (size * ADVANCE / 1000, size * LEADING / 1000);
    // a band and a little air for a header and for a footer
    let head = if setup.title || setup.date { BAND + height / 2 } else { 0 };
    let foot = if setup.number { BAND + height / 2 } else { 0 };
    let gutter = if setup.line_numbers { last.max(1).ilog10() as usize + 3 } else { 0 };
    let wide = ((sw - left - right) / advance).max(0) as usize;
    Grid {
        left,
        top: top + head,
        advance,
        height,
        gutter,
        columns: wide.saturating_sub(gutter).max(1),
        rows: (((sh - top - bottom - head - foot) / height).max(1)) as usize,
    }
}

/// A row of a page.
pub struct Row {
    /// The line's number, on its first row.
    pub number: Option<usize>,
    pub bold: bool,
    pub cells: Vec<(char, u32)>,
}

/// Where each page starts: the line, and the row of that line.
#[derive(Default)]
struct Pages {
    starts: Vec<(usize, usize)>,
    /// The line after the last one.
    end: usize,
    current: usize,
}

pub struct TextDoc<'a> {
    pub lines: &'a mut dyn Lines,
    options: Options,
    /// The grid and the lines the pages were made for.
    made: Option<(Grid, (usize, usize))>,
    pages: Pages,
    /// The glyphs written so far and the character each stands for.
    used: Vec<(u16, char)>,
    /// The embedded font, unpacked when the first page is written.
    font: Vec<u8>,
    line: String,
    runs: Vec<Run>,
    cells: Vec<Cell>,
}

impl<'a> TextDoc<'a> {
    pub fn new(lines: &'a mut dyn Lines, mut options: Options) -> TextDoc<'a> {
        options.tab_width = if options.tab_width == 0 { 4 } else { options.tab_width.min(16) };
        TextDoc { lines, options, made: None, pages: Pages::default(), used: Vec::new(), font: Vec::new(), line: String::new(), runs: Vec::new(), cells: Vec::new() }
    }

    fn read(&mut self, index: usize) {
        self.line.clear();
        self.runs.clear();
        self.lines.line(index, &mut self.line, &mut self.runs);
        expand(&self.line, &mut self.runs, self.options.tab_width, &mut self.cells);
    }

    /// Break the text into pages, if the grid or the lines changed. Returns their number, at least 1.
    pub fn paginate(&mut self, setup: &Setup, selection_only: bool) -> usize {
        let count = self.lines.count();
        let (first, last) = match self.lines.selection().filter(|_| selection_only) {
            Some((a, b)) => (a.min(b), a.max(b)),
            None => (0, count.saturating_sub(1)),
        };
        let range = (first.min(count), (last + 1).min(count));
        let grid = grid(setup, range.1);
        if self.made != Some((grid, range)) {
            self.made = Some((grid, range));
            let current = self.lines.current();
            let mut pages = Pages { starts: alloc::vec![(range.0, 0)], end: range.1, current: 0 };
            let mut free = grid.rows;
            for line in range.0..range.1 {
                self.read(line);
                for (row, _) in rows(&self.cells, grid.columns).enumerate() {
                    if free == 0 {
                        pages.starts.push((line, row));
                        free = grid.rows;
                    }
                    free -= 1;
                    if line == current && row == 0 {
                        pages.current = pages.starts.len() - 1;
                    }
                }
            }
            self.pages = pages;
        }
        self.pages.starts.len()
    }

    /// The page of the line the user is at.
    pub fn current(&self) -> usize {
        self.pages.current
    }

    /// The rows of page `index`, after `paginate`.
    pub fn page(&mut self, index: usize) -> Vec<Row> {
        let mut out = Vec::new();
        let (Some((grid, _)), Some(&(mut line, mut skip))) = (self.made, self.pages.starts.get(index)) else { return out };
        while out.len() < grid.rows && line < self.pages.end {
            self.read(line);
            let bold = self.options.bold_first && line == 0;
            for (row, (from, to)) in rows(&self.cells, grid.columns).enumerate().skip(skip) {
                if out.len() == grid.rows {
                    break;
                }
                out.push(Row { number: (row == 0).then_some(line + 1), bold, cells: self.cells[from..to].to_vec() });
            }
            (line, skip) = (line + 1, 0);
        }
        out
    }

    /// Page `index` as pixels, `number` of `count` in the footer.
    pub fn preview(&mut self, setup: &Setup, index: usize, dpi100: u32, marks: &Marks, number: usize, count: usize) -> Option<Sheet> {
        let mut out = Sheet::blank(setup, dpi100)?;
        let px = |cpt: i64| (cpt * i64::from(dpi100) / 720_000) as i32;
        let grid = grid(setup, self.made?.1 .1);
        // the screen font is 8 pixels wide, which at 96 dpi is the advance of 10 points
        let scale = (u64::from(dpi100) * u64::from(setup.font) / 10) as u32;
        let room = out.width as i32;
        for (row, content) in self.page(index).iter().enumerate() {
            let y = px(grid.top + row as i64 * grid.height);
            let mut put = |column: usize, text: &str, color: u32, bold: bool| {
                let line = (marks.text)(text);
                let x = px(grid.left + column as i64 * grid.advance);
                out.write(&line, x, y, room, scale, color);
                if bold {
                    out.write(&line, x + 1, y, room, scale, color);
                }
            };
            if let Some(n) = content.number.filter(|_| setup.line_numbers) {
                let text = format!("{:>width$}", n, width = grid.gutter.saturating_sub(2));
                put(0, &text, NUMBER, false);
            }
            // the screen font has no combining marks, so the small picture leaves them out
            for (column, text, color) in stretches(&content.cells).into_iter().filter(|s| !s.1.starts_with(combining)) {
                put(grid.gutter + column, &text, color, content.bold);
            }
        }
        compose::header(&mut out, setup, marks, dpi100, number, count);
        out.finish(setup);
        Some(out)
    }

    /// Add page `index` to the file as text, `number` of `count` in the footer.
    pub fn write(&mut self, writer: &mut Writer, setup: &Setup, index: usize, title: &str, date: &str, number: usize, count: usize) -> Option<()> {
        if self.font.is_empty() {
            self.font = unpacked()?;
        }
        let rows = self.page(index);
        let font = Font::new(&self.font);
        let grid = grid(setup, self.made?.1 .1);
        let (sw, sh) = setup.sheet();
        let mut content = String::from("BT\n");
        let mut set = Setter { out: &mut content, font: &font, used: &mut self.used, sheet: sh, gray: setup.gray };

        // header and footer, at 9 points in their bands
        let [top, bottom, left, right] = setup.margin().map(|m| m.max(crate::setup::cpt(4)));
        let small = 900 * ADVANCE / 1000;
        let width = |text: &str| text.chars().count() as i64 * small;
        let head = top + BAND / 6 + 900;
        if setup.title {
            let fits = ((sw - left - right) * 2 / 3 / small).max(0) as usize;
            set.text(left, head, 900, 0, false, title.chars().take(fits))?;
        }
        if setup.date {
            set.text(sw - right - width(date), head, 900, 0, false, date.chars())?;
        }
        if setup.number {
            let label = format!("{} / {}", number + 1, count);
            set.text((sw - width(&label)) / 2, sh - bottom - BAND + BAND / 6 + 900, 900, 0, false, label.chars())?;
        }

        let size = i64::from(setup.font) * 100;
        for (row, line) in rows.iter().enumerate() {
            let y = grid.top + row as i64 * grid.height + size * BASELINE / 1000;
            if let Some(n) = line.number.filter(|_| setup.line_numbers) {
                let text = format!("{:>width$}", n, width = grid.gutter.saturating_sub(2));
                set.text(grid.left, y, size, NUMBER, false, text.chars())?;
            }
            for (column, text, color) in stretches(&line.cells) {
                let x = grid.left + (grid.gutter + column) as i64 * grid.advance;
                set.text(x, y, size, color, line.bold, text.chars())?;
            }
        }
        content.push_str("ET\n");
        writer.text_page((sw, sh), &compress_to_vec_zlib(content.as_bytes(), COMPRESSION))
    }

    /// Embed the font with the glyphs that were written, after the last page.
    pub fn finish(&mut self, writer: &mut Writer) -> Option<()> {
        if self.font.is_empty() {
            self.font = unpacked()?;
        }
        let font = Font::new(&self.font);
        self.used.sort_unstable();
        self.used.dedup_by_key(|u| u.0);
        let glyphs: Vec<u16> = self.used.iter().map(|u| u.0).collect();
        let program = font.subset(&glyphs)?;
        let unicode = to_unicode(&self.used);
        writer.font(&Embedded {
            program: &compress_to_vec_zlib(&program, COMPRESSION),
            length: program.len(),
            unicode: &compress_to_vec_zlib(unicode.as_bytes(), COMPRESSION),
            metrics: font.metrics()?,
        })
    }
}

fn unpacked() -> Option<Vec<u8>> {
    miniz_oxide::inflate::decompress_to_vec_zlib(FONT).ok()
}

/// A row as stretches of one colour: (column, characters, colour). A combining mark starts a stretch of its own
/// in the column of the character it stands on, because it must not move what follows.
fn stretches(cells: &[Cell]) -> Vec<(usize, String, u32)> {
    let mut out: Vec<(usize, String, u32)> = Vec::new();
    let (mut column, mut broken) = (0usize, true);
    for &(c, color) in cells {
        if combining(c) {
            // the font draws a mark to the left of where it is set
            out.push((column, String::from(c), color));
            broken = true;
            continue;
        }
        match out.last_mut().filter(|s| !broken && s.2 == color) {
            Some(s) => s.1.push(c),
            None => out.push((column, String::from(c), color)),
        }
        (column, broken) = (column + 1, false);
    }
    out
}

/// Writes text operators into a content stream and notes the glyphs they use.
struct Setter<'a> {
    out: &'a mut String,
    font: &'a Font<'a>,
    used: &'a mut Vec<(u16, char)>,
    /// The height of the sheet: the file counts from the bottom.
    sheet: i64,
    gray: bool,
}

impl Setter<'_> {
    /// `text` from (x, y), y being the line the letters stand on, in `size` and `color`.
    fn text(&mut self, x: i64, y: i64, size: i64, color: u32, bold: bool, text: impl Iterator<Item = char>) -> Option<()> {
        let fallback = self.font.glyph('?')?;
        let mut hex = String::new();
        for c in text {
            let (glyph, c) = self.font.glyph(c).map_or((fallback, '?'), |g| (g, c));
            // a page repeats its characters: the list is thinned as it grows
            if self.used.last() != Some(&(glyph, c)) {
                self.used.push((glyph, c));
                if self.used.len() >= 8192 {
                    self.used.sort_unstable();
                    self.used.dedup_by_key(|u| u.0);
                }
            }
            write!(hex, "{:04X}", glyph).ok()?;
        }
        if hex.is_empty() {
            return Some(());
        }
        let (mut r, mut g, mut b) = (color >> 16 & 255, color >> 8 & 255, color & 255);
        if self.gray {
            let v = (r * 299 + g * 587 + b * 114 + 500) / 1000;
            (r, g, b) = (v, v, v);
        }
        let part = |v: u32| Number(i64::from(v) * 100 / 255);
        // heavy text is filled and outlined, so that one font serves and the text stays text
        let heavy = if bold { "2 Tr 0.3 w " } else { "0 Tr " };
        writeln!(
            self.out,
            "{}{} {} {} rg {} {} {} RG /F {} Tf 1 0 0 1 {} {} Tm <{}> Tj",
            heavy,
            part(r),
            part(g),
            part(b),
            part(r),
            part(g),
            part(b),
            Number(size),
            Number(x),
            Number(self.sheet - y),
            hex
        )
        .ok()
    }
}

/// Hundredths as a PDF number.
struct Number(i64);

impl core::fmt::Display for Number {
    fn fmt(&self, f: &mut core::fmt::Formatter) -> core::fmt::Result {
        let sign = if self.0 < 0 { "-" } else { "" };
        write!(f, "{}{}.{:02}", sign, self.0.abs() / 100, self.0.abs() % 100)
    }
}

/// The CMap that says which character each glyph stands for.
fn to_unicode(used: &[(u16, char)]) -> String {
    let mut out = String::from(
        "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n\
         /CIDSystemInfo <</Registry (Adobe) /Ordering (UCS) /Supplement 0>> def\n\
         /CMapName /Adobe-Identity-UCS def\n/CMapType 2 def\n\
         1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n",
    );
    for part in used.chunks(100) {
        let _ = writeln!(out, "{} beginbfchar", part.len());
        for &(glyph, c) in part {
            let mut units = [0; 2];
            let _ = write!(out, "<{:04X}> <", glyph);
            for unit in c.encode_utf16(&mut units) {
                let _ = write!(out, "{:04X}", unit);
            }
            out.push_str(">\n");
        }
        out.push_str("endbfchar\n");
    }
    out.push_str("endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n");
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    struct Text(Vec<&'static str>, Option<(usize, usize)>, usize);
    impl Lines for Text {
        fn name(&self) -> &str {
            "t.txt"
        }
        fn count(&self) -> usize {
            self.0.len()
        }
        fn line(&mut self, i: usize, out: &mut String, _: &mut Vec<Run>) {
            out.push_str(self.0[i]);
        }
        fn current(&self) -> usize {
            self.2
        }
        fn selection(&self) -> Option<(usize, usize)> {
            self.1
        }
    }

    fn cells(s: &str) -> Vec<Cell> {
        let mut out = Vec::new();
        expand(s, &mut [], 4, &mut out);
        out
    }

    fn wrapped(s: &str, columns: usize) -> Vec<String> {
        let c = cells(s);
        rows(&c, columns).map(|(a, b)| c[a..b].iter().map(|c| c.0).collect()).collect()
    }

    #[test]
    fn lines_wrap_at_spaces() {
        assert_eq!(wrapped("one two three", 8), ["one two ", "three"]);
        assert_eq!(wrapped("abcdefgh", 3), ["abc", "def", "gh"]);
        assert_eq!(wrapped("", 3), [""]);
        // a combining mark takes no column
        assert_eq!(wrapped("e\u{301}e\u{301}e", 3), ["e\u{301}e\u{301}e"]);
        assert_eq!(cells("a\tb").len(), 5);
    }

    #[test]
    fn colours_follow_the_runs() {
        let mut out = Vec::new();
        expand("abcd", &mut [Run { start: 2, end: 3, color: 0xFF0000 }, Run { start: 0, end: 1, color: 0xFF }], 4, &mut out);
        assert_eq!(out.iter().map(|c| c.1).collect::<Vec<_>>(), [0xFF, 0, 0xFF0000, 0]);
    }

    #[test]
    fn pages_break_and_a_selection_is_a_document_of_its_own() {
        let mut text = Text(alloc::vec!["x"; 200], Some((150, 151)), 130);
        let setup = Setup { line_numbers: true, ..Setup::text() };
        let mut doc = TextDoc::new(&mut text, Options::default());
        let per_page = grid(&setup, 200).rows;
        assert_eq!(doc.paginate(&setup, false), 200usize.div_ceil(per_page));
        assert_eq!(doc.current(), 130 / per_page);
        assert_eq!(doc.page(1)[0].number, Some(per_page + 1));
        assert_eq!(doc.paginate(&setup, true), 1);
        assert_eq!(doc.page(0).len(), 2);
        assert_eq!(doc.page(0)[0].number, Some(151));
    }

    #[test]
    fn an_empty_text_is_one_empty_page() {
        let mut text = Text(Vec::new(), None, 0);
        let mut doc = TextDoc::new(&mut text, Options::default());
        assert_eq!(doc.paginate(&Setup::text(), false), 1);
        assert!(doc.page(0).is_empty());
    }

    #[test]
    fn the_file_embeds_a_small_font() {
        let data = miniz_oxide::inflate::decompress_to_vec_zlib(FONT).unwrap();
        let font = Font::new(&data);
        for c in "Tiếng Việt: ễ ợ Đ ư ─ │".chars().filter(|c| *c != ' ') {
            assert!(font.glyph(c).is_some(), "{c}");
        }
        assert_eq!(font.metrics().unwrap().advance, 600);
        let used: Vec<u16> = "Việt".chars().filter_map(|c| font.glyph(c)).collect();
        let small = font.subset(&used).unwrap();
        assert!(small.len() < data.len() / 2, "{} of {}", small.len(), data.len());
    }
}
