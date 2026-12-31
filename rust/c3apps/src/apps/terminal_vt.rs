//! The terminal's screen model: a character grid with scrollback and a small VT100/ANSI parser.
//! No drawing and no kernel calls here. `feed` never allocates: the grids are buffers made at start.
//!
//! There are two screens. The main one has the scrollback. The alternate one (modes 1049, 1047, 47) is
//! what full-screen programs draw on, so that the text before them is back when they end; it has no
//! scrollback. The fields `cells`, `wrapped`, `total`, `base` and `hist` are those of the screen that is
//! shown; `other` holds the same five of the one that is not.

use alloc::vec::Vec;

/// Color indexes of a cell: 0-7 normal, 8-15 bright, then the two defaults.
pub const DEF_FG: u8 = 16;
pub const DEF_BG: u8 = 17;
pub const BOLD: u8 = 1;
pub const REVERSE: u8 = 2;
pub const UNDERLINE: u8 = 4;
/// The first cell of a character that is two cells wide, and the cell after it (which holds no character).
pub const WIDE: u8 = 8;
pub const WIDE_REST: u8 = 16;
/// The last cell of a line that was left empty because a wide character did not fit there any more.
/// It is not part of the text: copy and wrapping the text again pass over it.
pub const PAD: u8 = 32;
/// Stored for a byte sequence that is not UTF-8. No font has it as a glyph here: it shows as the box.
pub const REPLACEMENT: u32 = 0xFFFD;
/// Enough for bold, a true-color text color and a true-color background in one sequence.
const MAX_PARAMS: usize = 16;
/// `fg_src` / `bg_src` of a color that was asked for as one of the 16, not reduced from a larger palette.
const EXACT: u32 = !0;

/// One character cell, 5 bytes: the code point (21 bits), the two colors (5 bits each) and the attributes
/// (6 bits).
/// A screen of 80 x 24 with 500 lines of scrollback is 210 KB (it was 168 KB with one byte per character).
#[derive(Clone, Copy, PartialEq)]
pub struct Cell {
    cp: [u8; 3],
    style: [u8; 2],
}

impl Cell {
    const fn new(cp: u32, pen: Pen) -> Cell {
        let style = pen.fg as u16 | (pen.bg as u16) << 5 | (pen.attr as u16) << 10;
        Cell { cp: [cp as u8, (cp >> 8) as u8, (cp >> 16) as u8], style: [style as u8, (style >> 8) as u8] }
    }
    /// The character: a Unicode code point (0 in the second cell of a wide character).
    pub fn ch(&self) -> u32 {
        self.cp[0] as u32 | (self.cp[1] as u32) << 8 | (self.cp[2] as u32) << 16
    }
    fn style(&self) -> u16 {
        self.style[0] as u16 | (self.style[1] as u16) << 8
    }
    /// Color indexes: 0-15, `DEF_FG`, `DEF_BG`.
    pub fn fg(&self) -> u8 {
        (self.style() & 31) as u8
    }
    pub fn bg(&self) -> u8 {
        (self.style() >> 5 & 31) as u8
    }
    /// `BOLD`, `REVERSE`, `UNDERLINE`, `WIDE`, `WIDE_REST`, `PAD` bits.
    pub fn attr(&self) -> u8 {
        (self.style() >> 10) as u8
    }
}

/// The DEC line-drawing character set (ESC ( 0): what the bytes 0x60 to 0x7E stand for. Programs built on
/// curses draw their frames with it: without it a border shows as "lqqqk".
const LINE_DRAWING: [u16; 31] = [
    0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514,
    0x253C, 0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534, 0x252C, 0x2502, 0x2264, 0x2265, 0x03C0,
    0x2260, 0x00A3, 0x00B7,
];

/// What ESC 7 saves and ESC 8 brings back, as on a VT100: position, colors and attributes, character sets.
#[derive(Clone, Copy)]
struct Saved {
    x: usize,
    y: usize,
    pen: Pen,
    line_drawing: [bool; 2],
    shift: usize,
}

/// Colors and attributes of the text that is written next.
#[derive(Clone, Copy, PartialEq)]
struct Pen {
    fg: u8,
    bg: u8,
    attr: u8,
}

const PEN: Pen = Pen { fg: DEF_FG, bg: DEF_BG, attr: 0 };
const BLANK: Cell = Cell::new(b' ' as u32, PEN);

/// The slot among the 16 colors that is nearest to a color of the 256-color palette or to a true color. By
/// hue and lightness only, never by the values of a theme, so that a change of theme recolors the text as
/// it does for the 16: a color with little saturation is black, dark gray, light gray or white; any other
/// is the one of red, green, yellow, blue, magenta, cyan that has its strong channels, bright if it is light.
pub fn nearest16(r: u8, g: u8, b: u8) -> u8 {
    let (max, min) = (r.max(g).max(b), r.min(g).min(b));
    if max - min < 48 {
        return match (max as u16 + min as u16) / 2 {
            0..=63 => 0,
            64..=127 => 8,
            128..=191 => 7,
            _ => 15,
        };
    }
    let mid = (max as u16 + min as u16) / 2;
    let strong = |v: u8, bit: u8| if v as u16 > mid { bit } else { 0 };
    (strong(r, 1) | strong(g, 2) | strong(b, 4)) + if max >= 192 { 8 } else { 0 }
}

/// Color `n` of the 256-color palette as a slot among the 16: the first 16 are themselves, then the
/// 6 x 6 x 6 cube and the 24 grays through `nearest16`.
pub fn slot256(n: u16) -> u8 {
    const LEVEL: [u8; 6] = [0, 95, 135, 175, 215, 255];
    match n {
        0..=15 => n as u8,
        16..=231 => {
            let v = (n - 16) as usize;
            nearest16(LEVEL[v / 36], LEVEL[v / 6 % 6], LEVEL[v % 6])
        }
        _ => {
            let gray = (8 + 10 * (n.min(255) - 232)) as u8;
            nearest16(gray, gray, gray)
        }
    }
}

/// How many cells a character takes: 0 for combining marks and other characters without width (they are
/// not shown), 2 for East Asian wide and fullwidth characters and emoji, else 1. The table is the shell's
/// (`utf8_width()` in lib/utf8.c, through `sys::char_columns`): its line editor takes a character back
/// with one "\b \b" per column, so the two must count alike, and one table cannot drift apart.
pub fn width(cp: u32) -> usize {
    crate::sys::char_columns(cp)
}

/// Longest title that is kept.
const OSC_MAX: usize = 130;

#[derive(Clone, Copy, PartialEq)]
enum State {
    Ground,
    Esc,
    Csi,
    /// Operating system command (window title, ...): skipped up to BEL or ESC \.
    Osc,
    OscEsc,
    /// ESC # and a byte: skipped.
    Skip,
    /// ESC ( or ESC ) and a byte: the character set of G0 or G1.
    Charset0,
    Charset1,
}

/// The grid of the screen that is not shown (see the module comment).
struct Screen {
    cells: Vec<Cell>,
    wrapped: Vec<bool>,
    total: usize,
    base: usize,
    hist: usize,
}

/// What `resized` reads the main screen from, whichever screen is shown.
struct Lines<'a> {
    cells: &'a [Cell],
    wrapped: &'a [bool],
    total: usize,
    base: usize,
    hist: usize,
}

pub struct Vt {
    pub cols: usize,
    pub rows: usize,
    /// Lines in the ring: the screen plus the scrollback.
    total: usize,
    cells: Vec<Cell>,
    /// Per ring line: the text continues on the next line (it was wrapped at the right edge).
    wrapped: Vec<bool>,
    /// Ring line that is screen row 0.
    base: usize,
    /// Scrollback lines that hold text.
    pub hist: usize,
    pub cx: usize,
    pub cy: usize,
    /// The cursor is past the last column: the next character starts a new line.
    wrap: bool,
    pen: Pen,
    saved: Saved,
    /// Is G0, is G1 the line-drawing set; and which of the two is in use (SI selects G0, SO G1).
    line_drawing: [bool; 2],
    shift: usize,
    /// The last character written, for "repeat" (CSI n b). 0: none.
    last: u32,
    /// Insert mode (CSI 4 h): a character pushes the rest of its line to the right.
    insert: bool,
    /// Auto-wrap (mode 7, on by default): text that reaches the right edge goes on in the next line.
    autowrap: bool,
    pub cursor_on: bool,
    other: Screen,
    /// The alternate screen is shown.
    pub on_alt: bool,
    /// Cursor and pen of the main screen as they were when the alternate screen was entered.
    main_saved: (usize, usize, Pen),
    /// Scroll region (DECSTBM): rows `top..bot` scroll, the rest stays. The whole screen by default.
    top: usize,
    bot: usize,
    /// Cursor keys send ESC O A instead of ESC [ A (DECCKM, mode 1).
    pub app_cursor: bool,
    /// A paste is to be wrapped in ESC [ 200 ~ and ESC [ 201 ~ (mode 2004).
    pub bracketed: bool,
    state: State,
    params: [u16; MAX_PARAMS],
    np: usize,
    /// Bit i: parameter i was joined to the one before it with a colon (38:5:n) instead of a semicolon.
    colons: u16,
    /// The text color that was asked for (`pen.fg` is the default instead while it would be the
    /// background's), and where the two colors come from: `EXACT`, or the 0xRRGGBB they were reduced from.
    fg_want: u8,
    fg_src: u32,
    bg_src: u32,
    private: bool,
    /// One bit per screen row that changed since the last `take_dirty`.
    dirty: u64,
    /// Lines the screen scrolled up since the last `take_dirty`.
    scrolled: usize,
    /// Answer to a status request (ESC [ 6 n), to be sent to the session.
    pub reply: [u8; 16],
    pub reply_len: usize,
    /// What the program last set as its title (OSC 0 or 2), empty if nothing; `title_changed` until looked at.
    pub title: Vec<u8>,
    pub title_changed: bool,
    osc: Vec<u8>,
    /// UTF-8 decoder: bytes still to come of the character being read, what was read of it so far, and
    /// the smallest code point its length may encode. The state survives the end of `feed`'s data, so a
    /// character may be split between two reads from the pty.
    utf_need: u8,
    utf_cp: u32,
    utf_min: u32,
    /// A bad sequence was answered with one box: the continuation bytes that follow it belong to it.
    utf_skip: bool,
}

impl Vt {
    /// `rows` is limited to 64 (one dirty bit each).
    pub fn new(cols: usize, rows: usize, scrollback: usize) -> Vt {
        let (cols, rows) = (cols.max(2), rows.clamp(2, 64));
        let total = rows + scrollback;
        Vt {
            cols,
            rows,
            total,
            cells: alloc::vec![BLANK; cols * total],
            wrapped: alloc::vec![false; total],
            base: 0,
            hist: 0,
            cx: 0,
            cy: 0,
            wrap: false,
            pen: PEN,
            saved: Saved { x: 0, y: 0, pen: PEN, line_drawing: [false; 2], shift: 0 },
            line_drawing: [false; 2],
            shift: 0,
            last: 0,
            insert: false,
            autowrap: true,
            cursor_on: true,
            other: Screen { cells: alloc::vec![BLANK; cols * rows], wrapped: alloc::vec![false; rows], total: rows, base: 0, hist: 0 },
            on_alt: false,
            main_saved: (0, 0, PEN),
            top: 0,
            bot: rows,
            app_cursor: false,
            bracketed: false,
            state: State::Ground,
            params: [0; MAX_PARAMS],
            np: 0,
            colons: 0,
            fg_want: DEF_FG,
            fg_src: EXACT,
            bg_src: EXACT,
            private: false,
            dirty: !0,
            scrolled: 0,
            reply: [0; 16],
            reply_len: 0,
            title: Vec::new(),
            title_changed: false,
            osc: Vec::new(),
            utf_need: 0,
            utf_cp: 0,
            utf_min: 0,
            utf_skip: false,
        }
    }

    /// The same text on a grid of another size. On the main screen, lines that were wrapped at the right
    /// edge are joined and wrapped again at the new width; the scrollback is kept and what is below the
    /// cursor is dropped. The alternate screen keeps its top left part (a full-screen program draws again).
    pub fn resized(&self, cols: usize, rows: usize) -> Vt {
        // the main screen and its cursor, whichever screen is shown
        let (m, mcx, mcy) = if self.on_alt {
            let o = &self.other;
            (Lines { cells: &o.cells, wrapped: &o.wrapped, total: o.total, base: o.base, hist: o.hist }, self.main_saved.0, self.main_saved.1)
        } else {
            (Lines { cells: &self.cells, wrapped: &self.wrapped, total: self.total, base: self.base, hist: self.hist }, self.cx, self.cy)
        };
        let mut n = Vt::new(cols, rows, m.total - self.rows);
        let last = m.hist + mcy; // old lines 0..=last, oldest first
        let mut col = 0; // next free column of the line being written
        let mut cursor = None;
        for i in 0..=last {
            let line = (m.base + m.total - m.hist + i) % m.total;
            let src = &m.cells[line * self.cols..(line + 1) * self.cols];
            let joined = m.wrapped[line] && i != last;
            let mut len = if joined { self.cols } else { src.iter().rposition(|c| *c != BLANK).map_or(0, |p| p + 1) };
            if i == last {
                len = len.max(mcx + 1);
            }
            for (x, cell) in src[..len].iter().enumerate() {
                if cell.attr() & PAD != 0 && !(i == last && x == mcx) {
                    continue; // left empty in front of a wide character at the old width: not text
                }
                if cell.attr() & WIDE != 0 && col + 1 == n.cols {
                    // a wide character does not fit in the last column: it starts the next line
                    let at = n.start(n.cy) + col;
                    n.cells[at] = Cell::new(b' ' as u32, Pen { attr: PAD, ..PEN });
                    col += 1;
                }
                if col == n.cols {
                    let l = n.start(n.cy) / n.cols;
                    n.wrapped[l] = true;
                    n.resize_feed(&mut cursor);
                    col = 0;
                }
                if i == last && x == mcx {
                    cursor = Some((col, n.cy));
                }
                let at = n.start(n.cy) + col;
                n.cells[at] = *cell;
                col += 1;
            }
            if !joined && i != last {
                n.resize_feed(&mut cursor);
                col = 0;
            }
        }
        let (cx, cy) = cursor.unwrap_or((0, n.cy));
        n.cx = cx;
        n.cy = cy;
        if self.on_alt {
            n.main_saved = (cx, cy, self.main_saved.2);
            n.swap_screens();
            n.on_alt = true;
            for r in 0..n.rows.min(self.rows) {
                let (from, to, w) = (self.start(r), n.start(r), n.cols.min(self.cols));
                n.cells[to..to + w].copy_from_slice(&self.cells[from..from + w]);
            }
            n.cx = self.cx.min(n.cols - 1);
            n.cy = self.cy.min(n.rows - 1);
        }
        n.pen = self.pen;
        n.title = self.title.clone();
        (n.fg_want, n.fg_src, n.bg_src) = (self.fg_want, self.fg_src, self.bg_src);
        n.cursor_on = self.cursor_on;
        n.app_cursor = self.app_cursor;
        n.bracketed = self.bracketed;
        n.line_drawing = self.line_drawing;
        n.shift = self.shift;
        n.insert = self.insert;
        n.autowrap = self.autowrap;
        n.dirty = !0;
        n.scrolled = 0;
        n
    }

    /// Show the other screen: the five fields of the grid change places with `other`.
    fn swap_screens(&mut self) {
        core::mem::swap(&mut self.cells, &mut self.other.cells);
        core::mem::swap(&mut self.wrapped, &mut self.other.wrapped);
        core::mem::swap(&mut self.total, &mut self.other.total);
        core::mem::swap(&mut self.base, &mut self.other.base);
        core::mem::swap(&mut self.hist, &mut self.other.hist);
        self.top = 0;
        self.bot = self.rows;
        self.wrap = false;
        self.dirty = !0;
        self.scrolled = 0;
    }

    /// Modes 47, 1047 and 1049 set: show the alternate screen. 1047 and 1049 start with it empty.
    fn enter_alt(&mut self, mode: u16) {
        if self.on_alt {
            return;
        }
        self.main_saved = (self.cx, self.cy, self.pen);
        self.swap_screens();
        self.on_alt = true;
        if mode != 47 {
            for r in 0..self.rows {
                self.clear_cells(r, 0, self.cols);
            }
        }
    }

    /// The modes reset: the main screen is back as it was, scrollback included. 1049 also puts the cursor
    /// and the colors back where they were when the alternate screen was entered.
    fn leave_alt(&mut self, mode: u16) {
        if !self.on_alt {
            return;
        }
        self.swap_screens();
        self.on_alt = false;
        if mode == 1049 {
            self.pen = self.main_saved.2;
            self.pen_is_exact();
            self.move_to(self.main_saved.0, self.main_saved.1);
        }
    }

    /// Line feed while re-wrapping: when the screen scrolls, the remembered cursor moves up with its line.
    fn resize_feed(&mut self, cursor: &mut Option<(usize, usize)>) {
        if self.cy + 1 == self.rows {
            if let Some(c) = cursor {
                c.1 = c.1.saturating_sub(1);
            }
        }
        self.line_feed();
    }

    /// Line `n` counted from the top of the live screen (negative: scrollback, down to -hist), and
    /// whether its text continues on the next line.
    pub fn line(&self, n: isize) -> (&[Cell], bool) {
        let n = n.clamp(-(self.hist as isize), self.rows as isize - 1);
        let line = (self.base as isize + self.total as isize + n) as usize % self.total;
        (&self.cells[line * self.cols..(line + 1) * self.cols], self.wrapped[line])
    }

    /// Row `r` of the view that is `back` lines up in the scrollback (0 = the live screen).
    pub fn view_row(&self, r: usize, back: usize) -> &[Cell] {
        self.line(r as isize - back as isize).0
    }

    /// (changed rows as a bit mask, lines scrolled) since the last call.
    pub fn take_dirty(&mut self) -> (u64, usize) {
        let r = (self.dirty, self.scrolled);
        self.dirty = 0;
        self.scrolled = 0;
        r
    }

    pub fn touch_row(&mut self, r: usize) {
        if r < self.rows {
            self.dirty |= 1 << r;
        }
    }

    fn start(&self, r: usize) -> usize {
        ((self.base + r) % self.total) * self.cols
    }

    fn blank(&self) -> Cell {
        Cell::new(b' ' as u32, Pen { bg: self.pen.bg, ..PEN })
    }

    /// Cell `i` is about to be overwritten or erased: if it is one half of a wide character, the other
    /// half becomes a space, so that no half character is left on the screen.
    fn split_wide(&mut self, i: usize) {
        let attr = self.cells[i].attr();
        let b = self.blank();
        if attr & WIDE != 0 && (i + 1) % self.cols != 0 {
            self.cells[i + 1] = b;
        } else if attr & WIDE_REST != 0 && i % self.cols != 0 {
            self.cells[i - 1] = b;
        }
    }

    fn clear_cells(&mut self, r: usize, from: usize, to: usize) {
        let (s, b) = (self.start(r), self.blank());
        let (from, to) = (from.min(self.cols), to.min(self.cols));
        if from < to {
            self.split_wide(s + from);
            self.split_wide(s + to - 1);
        }
        for c in &mut self.cells[s + from..s + to] {
            *c = b;
        }
        if to >= self.cols {
            self.wrapped[s / self.cols] = false;
        }
        self.dirty |= 1 << r;
    }

    fn copy_row(&mut self, dst: usize, src: usize) {
        let (d, s) = (self.start(dst), self.start(src));
        self.cells.copy_within(s..s + self.cols, d);
        self.wrapped[d / self.cols] = self.wrapped[s / self.cols];
        self.dirty |= 1 << dst;
    }

    /// The whole screen moves up one line; the top line joins the scrollback. O(1): the ring turns.
    fn scroll_up(&mut self) {
        self.base = (self.base + 1) % self.total;
        self.hist = (self.hist + 1).min(self.total - self.rows);
        self.dirty >>= 1;
        self.scrolled += 1;
        self.clear_cells(self.rows - 1, 0, self.cols);
    }

    /// Where a block of lines that starts at row `top` ends: at the end of the scroll region when it
    /// starts inside it, else at the end of the screen.
    fn block_end(&self, top: usize) -> usize {
        if top < self.bot { self.bot } else { self.rows }
    }

    /// Lines from `top` to the end of its block move down by n (insert lines, reverse index).
    fn shift_down(&mut self, top: usize, n: usize) {
        let end = self.block_end(top);
        let n = n.min(end - top);
        for r in (top + n..end).rev() {
            self.copy_row(r, r - n);
        }
        for r in top..top + n {
            self.clear_cells(r, 0, self.cols);
        }
    }

    /// Lines below `top` in its block move up by n (delete lines, a scroll region); nothing enters the
    /// scrollback.
    fn shift_up(&mut self, top: usize, n: usize) {
        let end = self.block_end(top);
        let n = n.min(end - top);
        for r in top..end - n {
            self.copy_row(r, r + n);
        }
        for r in end - n..end {
            self.clear_cells(r, 0, self.cols);
        }
    }

    /// The scroll region moves up one line. When it is the whole screen, the top line joins the scrollback.
    fn scroll_region_up(&mut self) {
        if self.top == 0 && self.bot == self.rows {
            self.scroll_up();
        } else {
            self.shift_up(self.top, 1);
        }
    }

    fn line_feed(&mut self) {
        if self.cy + 1 == self.bot {
            self.scroll_region_up();
        } else if self.cy + 1 < self.rows {
            self.cy += 1;
        }
    }

    /// Reverse index: up one line; at the top of the scroll region the region moves down instead.
    fn reverse_feed(&mut self) {
        if self.cy == self.top {
            self.shift_down(self.top, 1);
        } else if self.cy > 0 {
            self.cy -= 1;
        }
    }

    /// Write a character at the cursor. A wide one takes two cells, and moves to the next line first when
    /// only the last column is left; a character without width is not shown.
    fn put(&mut self, cp: u32) {
        let w = width(cp);
        if w == 0 {
            return;
        }
        if w == 2 && !self.wrap && self.cx + 1 == self.cols {
            let i = self.start(self.cy) + self.cx;
            self.split_wide(i);
            self.cells[i] = Cell::new(b' ' as u32, Pen { bg: self.pen.bg, attr: PAD, ..PEN });
            self.wrap = true;
        }
        if self.wrap {
            self.wrap = false;
            let line = self.start(self.cy) / self.cols;
            self.wrapped[line] = true;
            self.cx = 0;
            self.line_feed();
        }
        let i = self.start(self.cy) + self.cx;
        self.last = cp;
        if self.insert {
            let end = self.start(self.cy) + self.cols;
            self.split_wide(end - 1);
            self.cells.copy_within(i..end - w, i + w);
        }
        self.split_wide(i);
        if w == 2 {
            self.split_wide(i + 1);
            self.cells[i] = Cell::new(cp, Pen { attr: self.pen.attr | WIDE, ..self.pen });
            self.cells[i + 1] = Cell::new(0, Pen { attr: self.pen.attr | WIDE_REST, ..self.pen });
        } else {
            self.cells[i] = Cell::new(cp, self.pen);
        }
        self.dirty |= 1 << self.cy;
        if self.cx + w >= self.cols {
            self.cx = self.cols - 1;
            self.wrap = self.autowrap;
        } else {
            self.cx += w;
        }
    }

    /// One byte of text (not a control character, not part of an escape sequence): the UTF-8 decoder.
    /// A sequence that is not UTF-8 (a wrong first byte, a missing or stray continuation byte, a longer
    /// form than needed, a surrogate, a value past U+10FFFF) gives one box. Returns false when `b` ended
    /// an unfinished character without being part of it: the caller then handles `b` as a new byte.
    fn text(&mut self, b: u8) -> bool {
        let continuation = b & 0xC0 == 0x80;
        if self.utf_need != 0 {
            if !continuation {
                self.utf_need = 0;
                self.put(REPLACEMENT); // cut short
                return false;
            }
            self.utf_cp = self.utf_cp << 6 | (b & 0x3F) as u32;
            self.utf_need -= 1;
            if self.utf_need == 0 {
                let cp = self.utf_cp;
                let ok = cp >= self.utf_min && cp <= 0x10FFFF && !(0xD800..=0xDFFF).contains(&cp);
                self.put(if ok { cp } else { REPLACEMENT });
            }
            return true;
        }
        if continuation {
            if !self.utf_skip {
                self.put(REPLACEMENT); // a continuation byte with nothing to continue
            }
            self.utf_skip = true;
            return true;
        }
        self.utf_skip = false;
        let (need, min, bits) = match b {
            0x20..=0x7E => {
                let drawn = self.line_drawing[self.shift] && b >= 0x60;
                self.put(if drawn { LINE_DRAWING[(b - 0x60) as usize] as u32 } else { b as u32 });
                return true;
            }
            0xC0..=0xDF => (1, 0x80, b & 0x1F), // 0xC0 and 0xC1 can only start a form that is too long
            0xE0..=0xEF => (2, 0x800, b & 0x0F),
            0xF0..=0xF7 => (3, 0x10000, b & 0x07),
            0xF8..=0xFF => {
                self.put(REPLACEMENT);
                self.utf_skip = true;
                return true;
            }
            _ => return true, // DEL
        };
        self.utf_need = need;
        self.utf_min = min;
        self.utf_cp = bits as u32;
        true
    }

    fn move_to(&mut self, x: usize, y: usize) {
        self.cx = x.min(self.cols - 1);
        self.cy = y.min(self.rows - 1);
        self.wrap = false;
    }

    /// Interpret output of the session.
    pub fn feed(&mut self, data: &[u8]) {
        for &b in data {
            // an unfinished character ends at anything that is not its continuation: one box, and the
            // byte is handled as if nothing had come before it
            if self.utf_need != 0 && b & 0xC0 != 0x80 {
                self.text(b);
            }
            match b {
                0x1B => self.state = if self.state == State::Osc { State::OscEsc } else { State::Esc },
                0x07 if self.state == State::Osc => {
                    self.state = State::Ground;
                    self.end_osc();
                }
                _ if self.state == State::Osc => {
                    if self.osc.len() < OSC_MAX {
                        self.osc.push(b);
                    }
                }
                // backspace, as on xterm: one column to the left, also after a character in the last column,
                // and nothing at the left edge
                0x08 => self.move_to(self.cx.saturating_sub(1), self.cy),
                0x09 => self.move_to((self.cx / 8 + 1) * 8, self.cy),
                0x0A..=0x0C => {
                    self.wrap = false;
                    self.line_feed();
                }
                0x0D => self.move_to(0, self.cy),
                0x0E => self.shift = 1, // SO: text is in G1
                0x0F => self.shift = 0, // SI: text is in G0
                0x00..=0x1F => {} // bell and the rest: ignored
                _ => match self.state {
                    State::Ground => {
                        self.text(b);
                    }
                    State::Esc if b < 0x80 => self.escape(b),
                    State::Csi if b < 0x80 => self.csi(b),
                    State::Esc | State::Csi => {
                        // not a byte of an escape sequence: the sequence is dropped, the text is kept
                        self.state = State::Ground;
                        self.text(b);
                    }
                    State::Charset0 | State::Charset1 => {
                        // '0' is the line-drawing set; 'B' and all others are taken as ASCII
                        self.line_drawing[(self.state == State::Charset1) as usize] = b == b'0';
                        self.state = State::Ground;
                    }
                    State::OscEsc => {
                        self.state = State::Ground;
                        self.end_osc();
                    }
                    State::Skip => self.state = State::Ground,
                    State::Osc => {}
                },
            }
            if b < 0x80 {
                self.utf_skip = false;
            }
        }
    }

    /// An operating system command has ended. Only the title is taken: "0;text" or "2;text".
    fn end_osc(&mut self) {
        if let [b'0' | b'2', b';', title @ ..] = self.osc.as_slice() {
            self.title = title.to_vec();
            self.title_changed = true;
        }
        self.osc.clear();
    }

    fn escape(&mut self, b: u8) {
        self.state = State::Ground;
        match b {
            b'[' => {
                self.state = State::Csi;
                self.params = [0; MAX_PARAMS];
                self.np = 0;
                self.colons = 0;
                self.private = false;
            }
            b']' => {
                self.state = State::Osc;
                self.osc.clear();
            }
            b'(' => self.state = State::Charset0,
            b')' => self.state = State::Charset1,
            b'#' => self.state = State::Skip,
            b'7' => self.saved = Saved { x: self.cx, y: self.cy, pen: self.pen, line_drawing: self.line_drawing, shift: self.shift },
            b'8' => {
                let s = self.saved;
                (self.pen, self.line_drawing, self.shift) = (s.pen, s.line_drawing, s.shift);
                self.pen_is_exact();
                self.move_to(s.x, s.y);
            }
            b'D' => self.line_feed(),
            b'E' => {
                self.move_to(0, self.cy);
                self.line_feed();
            }
            b'M' => self.reverse_feed(),
            b'c' => self.reset(),
            _ => {}
        }
    }

    fn reset(&mut self) {
        self.leave_alt(47);
        self.pen = PEN;
        self.pen_is_exact();
        self.cursor_on = true;
        self.app_cursor = false;
        self.bracketed = false;
        self.line_drawing = [false; 2];
        self.shift = 0;
        self.insert = false;
        self.autowrap = true;
        self.top = 0;
        self.bot = self.rows;
        for r in 0..self.rows {
            self.clear_cells(r, 0, self.cols);
        }
        self.move_to(0, 0);
    }

    /// Parameter i, or `def` when it is missing or 0.
    fn arg(&self, i: usize, def: usize) -> usize {
        if i < self.np && self.params[i] != 0 { self.params[i] as usize } else { def }
    }

    fn csi(&mut self, b: u8) {
        match b {
            b'0'..=b'9' => {
                self.np = self.np.max(1);
                let p = &mut self.params[self.np - 1];
                *p = p.saturating_mul(10).saturating_add((b - b'0') as u16);
            }
            b';' | b':' => {
                self.np = self.np.max(1);
                if self.np < MAX_PARAMS {
                    self.colons |= ((b == b':') as u16) << self.np;
                    self.np += 1;
                } else {
                    self.params[MAX_PARAMS - 1] = 0; // too many: the extra ones share the last slot
                }
            }
            b'?' | b'>' | b'=' | b'<' => self.private = true,
            0x20..=0x2F => {} // intermediate bytes: none of the supported sequences has one
            _ => {
                self.state = State::Ground;
                self.dispatch(b);
            }
        }
    }

    fn dispatch(&mut self, b: u8) {
        let (cols, rows) = (self.cols, self.rows);
        let n = self.arg(0, 1);
        if self.private {
            if b == b'h' || b == b'l' {
                let set = b == b'h';
                for i in 0..self.np {
                    let mode = self.params[i];
                    match mode {
                        1 => self.app_cursor = set,
                        7 => self.autowrap = set,
                        25 => {
                            self.cursor_on = set;
                            self.dirty |= 1 << self.cy;
                        }
                        m @ (47 | 1047 | 1049) => {
                            if set {
                                self.enter_alt(m)
                            } else {
                                self.leave_alt(m)
                            }
                        }
                        2004 => self.bracketed = set,
                        _ => {}
                    }
                }
            }
            return;
        }
        match b {
            b'A' => self.move_to(self.cx, self.cy.saturating_sub(n)),
            b'B' | b'e' => self.move_to(self.cx, self.cy + n),
            b'C' | b'a' => self.move_to(self.cx + n, self.cy),
            b'D' => self.move_to(self.cx.saturating_sub(n), self.cy),
            b'E' => self.move_to(0, self.cy + n),
            b'F' => self.move_to(0, self.cy.saturating_sub(n)),
            b'G' | b'`' => self.move_to(n - 1, self.cy),
            b'd' => self.move_to(self.cx, n - 1),
            b'H' | b'f' => self.move_to(self.arg(1, 1) - 1, n - 1),
            b'J' => match self.arg(0, 0) {
                0 => {
                    self.clear_cells(self.cy, self.cx, cols);
                    for r in self.cy + 1..rows {
                        self.clear_cells(r, 0, cols);
                    }
                }
                1 => {
                    for r in 0..self.cy {
                        self.clear_cells(r, 0, cols);
                    }
                    self.clear_cells(self.cy, 0, self.cx + 1);
                }
                2 | 3 => {
                    for r in 0..rows {
                        self.clear_cells(r, 0, cols);
                    }
                    if self.arg(0, 0) == 3 {
                        self.hist = 0;
                    }
                }
                _ => {}
            },
            b'K' => match self.arg(0, 0) {
                0 => self.clear_cells(self.cy, self.cx, cols),
                1 => self.clear_cells(self.cy, 0, self.cx + 1),
                2 => self.clear_cells(self.cy, 0, cols),
                _ => {}
            },
            b'L' => self.shift_down(self.cy, n),
            b'M' => self.shift_up(self.cy, n),
            b'P' | b'@' => {
                let n = n.min(cols - self.cx);
                let s = self.start(self.cy);
                let (from, end) = (s + self.cx, s + cols);
                if b == b'P' {
                    self.cells.copy_within(from + n..end, from);
                    self.clear_cells(self.cy, cols - n, cols);
                } else {
                    self.cells.copy_within(from..end - n, from + n);
                    self.clear_cells(self.cy, self.cx, self.cx + n);
                }
            }
            b'X' => self.clear_cells(self.cy, self.cx, self.cx + n),
            b'm' => self.sgr(),
            b'n' => {
                if self.arg(0, 0) == 6 {
                    self.report(self.cy + 1, self.cx + 1);
                } else if self.arg(0, 0) == 5 {
                    self.reply[..4].copy_from_slice(b"\x1b[0n");
                    self.reply_len = 4;
                }
            }
            b's' => (self.saved.x, self.saved.y) = (self.cx, self.cy), // the position only
            b'u' => self.move_to(self.saved.x, self.saved.y),
            b'b' => {
                // repeat the last character: curses draws long lines this way
                for _ in 0..if self.last == 0 { 0 } else { n.min(cols * rows) } {
                    self.put(self.last);
                }
            }
            b'h' | b'l' => {
                if self.params[..self.np].contains(&4) {
                    self.insert = b == b'h';
                }
            }
            b'r' => {
                // scroll region: rows top..=bottom, counted from 1; without arguments the whole screen
                let (top, bot) = (n - 1, self.arg(1, rows).min(rows));
                (self.top, self.bot) = if top + 1 < bot { (top, bot) } else { (0, rows) };
                self.move_to(0, 0);
            }
            b'S' => {
                for _ in 0..n.min(rows) {
                    self.scroll_region_up();
                }
            }
            b'T' => self.shift_down(self.top, n),
            b'c' => {
                if self.arg(0, 0) == 0 {
                    // "what are you?": a VT102
                    self.reply[..5].copy_from_slice(b"\x1b[?6c");
                    self.reply_len = 5;
                }
            }
            _ => {}
        }
    }

    /// Cursor position report: ESC [ row ; col R
    fn report(&mut self, row: usize, col: usize) {
        let mut n = 0;
        let mut push = |r: &mut [u8; 16], b: u8| {
            r[n] = b;
            n += 1;
        };
        push(&mut self.reply, 0x1B);
        push(&mut self.reply, b'[');
        for (v, end) in [(row, b';'), (col, b'R')] {
            let v = v.min(999);
            if v >= 100 {
                push(&mut self.reply, b'0' + (v / 100) as u8);
            }
            if v >= 10 {
                push(&mut self.reply, b'0' + (v / 10 % 10) as u8);
            }
            push(&mut self.reply, b'0' + (v % 10) as u8);
            push(&mut self.reply, end);
        }
        self.reply_len = n;
    }

    /// The colors of the pen were set from outside the SGR parser (reset, ESC 8, leaving the alternate
    /// screen): they are what was asked for.
    fn pen_is_exact(&mut self) {
        self.fg_want = self.pen.fg;
        self.fg_src = EXACT;
        self.bg_src = EXACT;
    }

    fn set_fg(&mut self, slot: u8, src: u32) {
        self.fg_want = slot;
        self.fg_src = src;
        self.legible();
    }

    fn set_bg(&mut self, slot: u8, src: u32) {
        self.pen.bg = slot;
        self.bg_src = src;
        self.legible();
    }

    /// Two different colors of a larger palette can be reduced to the same slot: text would vanish on its
    /// background. The text then takes the default color, which is drawn readably on any background.
    fn legible(&mut self) {
        let (fg, bg) = (self.fg_want, self.pen.bg);
        let reduced = self.fg_src != EXACT || self.bg_src != EXACT;
        let same_slot = fg < 16 && bg < 16 && fg & 7 == bg & 7; // the bright colors are drawn as the normal ones
        self.pen.fg = if reduced && self.fg_src != self.bg_src && same_slot { DEF_FG } else { fg };
    }

    /// The color after SGR 38 or 48 at parameter `i`: (slot and source, parameters used). None for the
    /// slot when the sequence is cut short or not a known form; its parameters are used up all the same, so
    /// that none of its numbers is taken for an attribute.
    fn extended_color(&self, i: usize, np: usize) -> (Option<(u8, u32)>, usize) {
        let rgb = |p: &[u16]| {
            let c = |v: u16| v.min(255) as u8;
            (nearest16(c(p[0]), c(p[1]), c(p[2])), (c(p[0]) as u32) << 16 | (c(p[1]) as u32) << 8 | c(p[2]) as u32)
        };
        let indexed = |n: u16| if n < 16 { (n as u8, EXACT) } else { (slot256(n), 0x0100_0000 | n as u32) };
        // the colon form: everything joined to the 38 belongs to it
        let joined = (i + 1..np).take_while(|&j| self.colons >> j & 1 != 0).count();
        if joined != 0 {
            let p = &self.params[i + 1..i + 1 + joined];
            let color = match (p[0], joined) {
                (5, 2..) => Some(indexed(p[1])),
                (2, 4) => Some(rgb(&p[1..])),
                (2, 5..) => Some(rgb(&p[2..])), // with a color space id before the three values
                _ => None,
            };
            return (color, joined);
        }
        // the semicolon form: 38;5;n or 38;2;r;g;b. Cut short: the rest of the sequence is dropped
        let left = np - i - 1;
        match if left != 0 { self.params[i + 1] } else { 0 } {
            5 if left >= 2 => (Some(indexed(self.params[i + 2])), 2),
            2 if left >= 4 => (Some(rgb(&self.params[i + 2..i + 5])), 4),
            _ => (None, left),
        }
    }

    /// Select graphic rendition: colors and attributes of the text that follows.
    fn sgr(&mut self) {
        let np = self.np.max(1);
        let mut i = 0;
        while i < np {
            let code = self.params[i];
            match code {
                0 => {
                    self.pen = PEN;
                    self.pen_is_exact();
                }
                1 => self.pen.attr |= BOLD,
                4 => self.pen.attr |= UNDERLINE,
                7 => self.pen.attr |= REVERSE,
                22 => self.pen.attr &= !BOLD,
                24 => self.pen.attr &= !UNDERLINE,
                27 => self.pen.attr &= !REVERSE,
                30..=37 => self.set_fg((code - 30) as u8, EXACT),
                39 => self.set_fg(DEF_FG, EXACT),
                40..=47 => self.set_bg((code - 40) as u8, EXACT),
                49 => self.set_bg(DEF_BG, EXACT),
                90..=97 => self.set_fg((code - 90 + 8) as u8, EXACT),
                100..=107 => self.set_bg((code - 100 + 8) as u8, EXACT),
                38 | 48 => {
                    // 256 colors and true color: reduced to the nearest of the 16
                    let (color, used) = self.extended_color(i, np);
                    if let Some((slot, src)) = color {
                        if code == 38 {
                            self.set_fg(slot, src)
                        } else {
                            self.set_bg(slot, src)
                        }
                    }
                    i += used;
                }
                _ => {}
            }
            i += 1;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::string::String;

    /// Row `r` of the live screen as text, without the spaces at its end.
    fn row(vt: &Vt, r: isize) -> String {
        let s: String = vt.line(r).0.iter().filter(|c| c.attr() & (WIDE_REST | PAD) == 0).filter_map(|c| char::from_u32(c.ch())).collect();
        String::from(s.trim_end())
    }

    #[test]
    fn alternate_screen_gives_the_main_screen_back() {
        let mut vt = Vt::new(20, 5, 50);
        for i in 0..8 {
            vt.feed(alloc::format!("line {}\r\n", i).as_bytes());
        }
        vt.feed(b"prompt$ ");
        let (hist, cx, cy) = (vt.hist, vt.cx, vt.cy);
        let before: alloc::vec::Vec<String> = (-(hist as isize)..5).map(|r| row(&vt, r)).collect();
        vt.feed(b"\x1b[?1049h");
        assert!(vt.on_alt);
        assert_eq!(vt.hist, 0);
        assert_eq!(row(&vt, 0), "");
        vt.feed(b"\x1b[H\x1b[31mEDITOR\r\n~\r\n~\r\n~\r\n~\r\n~\r\n~");
        assert_eq!(vt.hist, 0); // scrolling the alternate screen keeps nothing
        vt.feed(b"\x1b[?1049l");
        assert!(!vt.on_alt);
        assert_eq!((vt.hist, vt.cx, vt.cy), (hist, cx, cy));
        let after: alloc::vec::Vec<String> = (-(hist as isize)..5).map(|r| row(&vt, r)).collect();
        assert_eq!(before, after);
        vt.feed(b"x");
        assert_eq!(vt.line(cy as isize).0[cx].fg(), DEF_FG); // the color of before is back too
    }

    #[test]
    fn mode_47_keeps_the_alternate_text_and_1047_clears_it() {
        let mut vt = Vt::new(20, 5, 10);
        vt.feed(b"main\x1b[?47hALT\x1b[?47l");
        assert_eq!(row(&vt, 0), "main");
        vt.feed(b"\x1b[?47h");
        assert_eq!(row(&vt, 0), "    ALT");
        vt.feed(b"\x1b[?47l\x1b[?1047h");
        assert_eq!(row(&vt, 0), "");
        vt.feed(b"\x1b[?1047l");
        assert_eq!(row(&vt, 0), "main");
    }

    #[test]
    fn scroll_region_scrolls_only_its_rows() {
        let mut vt = Vt::new(10, 5, 10);
        vt.feed(b"a\r\nb\r\nc\r\nd\r\ne");
        vt.feed(b"\x1b[2;4r\x1b[4;1H\n"); // region rows 2-4, a line feed on its last row
        assert_eq!([row(&vt, 0), row(&vt, 1), row(&vt, 2), row(&vt, 3), row(&vt, 4)], ["a", "c", "d", "", "e"]);
        assert_eq!(vt.hist, 0);
        vt.feed(b"\x1b[2;1H\x1bM"); // reverse index on its first row
        assert_eq!([row(&vt, 0), row(&vt, 1), row(&vt, 2), row(&vt, 3), row(&vt, 4)], ["a", "", "c", "d", "e"]);
        vt.feed(b"\x1b[r\x1b[5;1H\n"); // the whole screen again: the top line goes to the scrollback
        assert_eq!(vt.hist, 1);
        assert_eq!(row(&vt, -1), "a");
    }

    #[test]
    fn resize_keeps_both_screens() {
        let mut vt = Vt::new(10, 4, 20);
        vt.feed(b"0123456789abcde\r\nsecond");
        vt.feed(b"\x1b[?1049h\x1b[HALT SCREEN");
        let vt = vt.resized(20, 6);
        assert!(vt.on_alt);
        assert_eq!(row(&vt, 0), "ALT SCREEN");
        let mut vt = vt;
        vt.feed(b"\x1b[?1049l");
        assert_eq!(row(&vt, 0), "0123456789abcde"); // wrapped at 10, one line at 20
        assert_eq!(row(&vt, 1), "second");
        assert_eq!((vt.cx, vt.cy), (6, 1));
    }

    #[test]
    fn utf8_is_decoded_also_when_split_between_reads() {
        let mut vt = Vt::new(20, 3, 0);
        let text = "a\u{e9}\u{2192}\u{20000}z".as_bytes(); // 1, 2, 3 and 4 bytes; the 4-byte one is a wide ideograph
        for piece in text.chunks(1) {
            vt.feed(piece);
        }
        assert_eq!(row(&vt, 0), "a\u{e9}\u{2192}\u{20000}z");
        assert_eq!(vt.cx, 6); // a, e-acute, arrow, two cells, z
        // widths that do not change between Unicode versions (emoji do, and are not tested)
        vt.feed("\r\n\u{D55C}\u{4E2D}a\u{323}\u{302}\u{200D}b".as_bytes()); // Hangul, CJK, a with two Vietnamese marks, a joiner
        assert_eq!((vt.cx, vt.cy), (6, 1));
        assert_eq!(vt.line(0).0[3].attr() & WIDE, WIDE);
        assert_eq!(vt.line(0).0[4].attr() & WIDE_REST, WIDE_REST);
    }

    #[test]
    fn bad_utf8_gives_one_box_each_and_swallows_nothing() {
        let cases: [(&[u8], &str); 9] = [
            (b"\xC0\x80A", "\u{FFFD}A"),                 // longer form than needed
            (b"\xE0\x80\x80A", "\u{FFFD}A"),             // the same with three bytes
            (b"\xED\xA0\x80A", "\u{FFFD}A"),             // a surrogate
            (b"\xF4\x90\x80\x80A", "\u{FFFD}A"),         // past U+10FFFF
            (b"\xE2\x82A", "\u{FFFD}A"),                 // cut short: the A is kept
            (b"\x80\x80\x80A", "\u{FFFD}A"),             // continuation bytes with nothing to continue
            (b"\xFF\x80A", "\u{FFFD}A"),                 // a byte that is never in UTF-8
            (b"\xE2\x82\x1b[1mB", "\u{FFFD}B"),          // cut short by an escape sequence, which still works
            (b"\xC3\xC3\xA9", "\u{FFFD}\u{e9}"),         // cut short by the start of a good character
        ];
        for (bytes, want) in cases {
            let mut vt = Vt::new(20, 3, 0);
            vt.feed(bytes);
            assert_eq!(row(&vt, 0), want, "{:x?}", bytes);
        }
        let mut vt = Vt::new(20, 3, 0);
        vt.feed(b"\xE2\x82\x1b[1mB");
        assert_eq!(vt.line(0).0[1].attr() & BOLD, BOLD);
    }

    #[test]
    fn wide_characters_keep_columns_and_never_leave_a_half() {
        let mut vt = Vt::new(6, 3, 0);
        vt.feed("abcde\u{4E2D}".as_bytes()); // no room in the last column: it goes to the next line
        assert_eq!(row(&vt, 0), "abcde");
        assert_eq!(row(&vt, 1), "\u{4E2D}");
        assert_eq!((vt.cx, vt.cy), (2, 1));
        vt.feed(b"\x1b[2;2HX"); // over its second half: the first half goes too
        assert_eq!(row(&vt, 1), " X");
        vt.feed("\x1b[3;1H\u{4E2D}\u{4E2D}\x1b[3;2HY".as_bytes()); // over the second half of one, next to another
        assert_eq!(row(&vt, 2), " Y\u{4E2D}");
        vt.feed("\x1b[3;1He\u{301}!".as_bytes()); // a combining mark takes no cell
        assert_eq!(vt.cx, 2);
        let vt = vt.resized(3, 3); // the wide character of line 3 does not fit at column 3 of 3
        assert_eq!(width(0x4E2D), 2);
        assert_eq!(vt.line(vt.cy as isize).0.len(), 3);
    }

    #[test]
    fn backspace_is_xterms() {
        let mut vt = Vt::new(6, 3, 0);
        vt.feed(b"abcdef\x08"); // from the last column, a character just written there: one to the left
        assert_eq!((vt.cx, vt.cy), (4, 0));
        vt.feed(b"\x1b[1;6Hfgh\r\x08"); // at the left edge of a continued line: stays
        assert_eq!((vt.cx, vt.cy), (0, 1));
        vt.feed("\x1b[2J\x1b[Habcde\u{4E2D}".as_bytes()); // a wide character that did not fit went down whole
        assert_eq!((row(&vt, 0), row(&vt, 1), vt.cx, vt.cy), (String::from("abcde"), String::from("\u{4E2D}"), 2, 1));
    }

    /// What the MeoOS shell's line editor writes to repaint its line (shell/shell.c, repaint()): from `up`
    /// rows above, the prompt and the line, a real new line after a full row, clear the rest, then the
    /// cursor to (row, col) counted from the prompt's row. Returns the row the cursor is left on.
    fn repaint(vt: &mut Vt, up: usize, text: &str, width: usize, row: usize, col: usize) -> usize {
        use alloc::format;
        if up != 0 {
            vt.feed(format!("\x1b[{}A", up).as_bytes());
        }
        vt.feed(b"\r");
        vt.feed(text.as_bytes());
        let (erow, ecol) = (text.len() / width, text.len() % width); // where the text ends (ASCII only here)
        if ecol == 0 && !text.is_empty() {
            vt.feed(b"\r\n"); // the last row is full: really go to the next one
        }
        vt.feed(b"\x1b[J");
        if (row, col) != (erow, ecol) {
            if erow > row {
                vt.feed(format!("\x1b[{}A", erow - row).as_bytes());
            }
            vt.feed(b"\r");
            if col != 0 {
                vt.feed(format!("\x1b[{}C", col).as_bytes());
            }
        }
        row
    }

    #[test]
    fn a_line_editor_can_repaint_a_wrapped_line() {
        let mut vt = Vt::new(10, 6, 20);
        vt.feed(b"before\r\n");
        // "$ " and 20 letters: two full rows and two letters on the third; the cursor goes to the middle
        let up = repaint(&mut vt, 0, "$ abcdefghijklmnopqrst", 10, 1, 4);
        assert_eq!((row(&vt, 1), row(&vt, 2), row(&vt, 3)), (String::from("$ abcdefgh"), String::from("ijklmnopqr"), String::from("st")));
        assert_eq!((vt.cx, vt.cy), (4, 2));
        // a letter is inserted there: everything after it moves, also across the edges
        let up = repaint(&mut vt, up, "$ abcdefghijklXmnopqrst", 10, 1, 5);
        assert_eq!((row(&vt, 1), row(&vt, 2), row(&vt, 3)), (String::from("$ abcdefgh"), String::from("ijklXmnopq"), String::from("rst")));
        assert_eq!((vt.cx, vt.cy), (5, 2));
        // letters are taken out until the line is exactly two rows: the third row is empty, the cursor on it
        let up = repaint(&mut vt, up, "$ abcdefghijklmnopqr", 10, 2, 0);
        assert_eq!((row(&vt, 2), row(&vt, 3), vt.cx, vt.cy), (String::from("ijklmnopqr"), String::new(), 0, 3));
        // and back to one row: what was below is cleared, the cursor ends behind the text
        repaint(&mut vt, up, "$ abc", 10, 0, 5);
        assert_eq!((row(&vt, 0), row(&vt, 1), row(&vt, 2), row(&vt, 3)), (String::from("before"), String::from("$ abc"), String::new(), String::new()));
        assert_eq!((vt.cx, vt.cy), (5, 1));
        // cursor movement with counts past the edges stops at the edges
        vt.feed(b"\x1b[99A\x1b[99C");
        assert_eq!((vt.cx, vt.cy), (9, 0));
        // a full row followed by CR LF is one row down, not two
        vt.feed(b"\x1b[2J\x1b[H0123456789\r\nx");
        assert_eq!((row(&vt, 1), vt.cy), (String::from("x"), 1));
    }

    #[test]
    fn line_drawing_character_set() {
        let mut vt = Vt::new(20, 4, 0);
        vt.feed(b"\x1b(0lqqk\x1b(Blqqk"); // G0 as line drawing, then ASCII again
        assert_eq!(row(&vt, 0), "\u{250C}\u{2500}\u{2500}\u{2510}lqqk");
        vt.feed(b"\r\n\x1b)0x\x0ex\x0fx"); // G1 as line drawing, used between SO and SI only
        assert_eq!(row(&vt, 1), "x\u{2502}x");
        vt.feed(b"\r\n\x1b(0\x1b[31m\x1b7\x1b(B\x1b[0mq\x1b8q"); // ESC 7 and ESC 8 keep the set and the color
        assert_eq!(row(&vt, 2), "\u{2500}");
        assert_eq!(vt.line(2).0[0].fg(), 1);
        vt.feed(b"\x1bcq"); // a full reset ends it
        assert_eq!(row(&vt, 0), "q");
        vt.feed(b"\x1b[2J\x1b[H\x1b(0q\x1b[5b\x1b(B"); // "repeat" draws the rest of a line
        assert_eq!(row(&vt, 0), "\u{2500}\u{2500}\u{2500}\u{2500}\u{2500}\u{2500}");
    }

    #[test]
    fn insert_mode_and_auto_wrap() {
        let mut vt = Vt::new(6, 2, 0);
        vt.feed(b"abcd\x1b[1;2H\x1b[4hXY\x1b[4lZ");
        assert_eq!(row(&vt, 0), "aXYZcd");
        vt.feed(b"\x1b[2J\x1b[H\x1b[?7labcdefgh"); // without auto-wrap the last column is written over
        assert_eq!((row(&vt, 0), row(&vt, 1)), (String::from("abcdeh"), String::new()));
        vt.feed(b"\x1b[?7h\x1b[Habcdefgh");
        assert_eq!(row(&vt, 1), "gh");
    }

    /// Text and background color of the cell that `seq` followed by "x" writes.
    fn colors(seq: &[u8]) -> (u8, u8, u8) {
        let mut vt = Vt::new(10, 2, 0);
        vt.feed(seq);
        vt.feed(b"x");
        let c = vt.line(0).0[0];
        (c.fg(), c.bg(), c.attr())
    }

    #[test]
    fn colors_of_larger_palettes_become_one_of_the_16() {
        assert_eq!(colors(b"\x1b[38;5;9m"), (9, DEF_BG, 0)); // the first 16 are themselves
        assert_eq!(colors(b"\x1b[38;5;196m"), (9, DEF_BG, 0)); // cube 5,0,0: bright red
        assert_eq!(colors(b"\x1b[38;5;22m"), (2, DEF_BG, 0)); // cube 0,1,0: green
        assert_eq!(colors(b"\x1b[48;5;21m"), (DEF_FG, 12, 0)); // cube 0,0,5: bright blue
        assert_eq!(colors(b"\x1b[38;5;232m"), (0, DEF_BG, 0)); // darkest gray: black
        assert_eq!(colors(b"\x1b[38;5;255m"), (15, DEF_BG, 0)); // lightest gray: white
        assert_eq!(colors(b"\x1b[38;2;255;200;0m"), (11, DEF_BG, 0)); // true color: yellow
        assert_eq!(colors(b"\x1b[38;2;0;128;128;48;2;128;0;128m"), (6, 5, 0)); // cyan on magenta
        assert_eq!(colors(b"\x1b[38:5:196m"), (9, DEF_BG, 0)); // the colon forms
        assert_eq!(colors(b"\x1b[38:2:255:200:0m"), (11, DEF_BG, 0));
        assert_eq!(colors(b"\x1b[38:2::255:200:0m"), (11, DEF_BG, 0)); // with an empty color space
        assert_eq!(colors(b"\x1b[1;38:5:196;4m"), (9, DEF_BG, BOLD | UNDERLINE)); // and what stands around them
        assert_eq!(colors(b"\x1b[1;38;2;1;2;3;48;2;250;250;250;4m"), (0, 15, BOLD | UNDERLINE));
        assert_eq!(nearest16(255, 255, 255), nearest16(250, 250, 250)); // no theme is asked: values only
    }

    #[test]
    fn reduced_colors_stay_legible() {
        // two different reds become the same slot (bright red is drawn as red): the text takes the default color
        assert_eq!(colors(b"\x1b[38;2;200;0;0;48;2;160;30;30m"), (DEF_FG, 1, 0));
        assert_eq!(colors(b"\x1b[48;5;160;38;5;124m"), (DEF_FG, 9, 0)); // whichever comes first
        assert_eq!(colors(b"\x1b[41;38;5;124m"), (DEF_FG, 1, 0)); // also against one of the 16
        // the text color is back when the background changes
        assert_eq!(colors(b"\x1b[38;2;200;0;0;48;2;160;30;30m\x1b[49m"), (9, DEF_BG, 0));
        // the same color for both was asked for: left alone, as with the 16
        assert_eq!(colors(b"\x1b[38;2;200;0;0;48;2;200;0;0m"), (9, 9, 0));
        assert_eq!(colors(b"\x1b[31;41m"), (1, 1, 0));
    }

    #[test]
    fn cut_short_color_sequences_set_nothing_else() {
        assert_eq!(colors(b"\x1b[38;5m"), (DEF_FG, DEF_BG, 0));
        assert_eq!(colors(b"\x1b[38m"), (DEF_FG, DEF_BG, 0));
        assert_eq!(colors(b"\x1b[38;5;1m"), (1, DEF_BG, 0)); // color 1, not bold
        assert_eq!(colors(b"\x1b[38;2;1;4m"), (DEF_FG, DEF_BG, 0)); // not bold, not underlined
        assert_eq!(colors(b"\x1b[48;2;7m"), (DEF_FG, DEF_BG, 0)); // not reversed
        assert_eq!(colors(b"\x1b[38;9;1;4m"), (DEF_FG, DEF_BG, 0)); // an unknown form: all of it is dropped
        assert_eq!(colors(b"\x1b[38:5m"), (DEF_FG, DEF_BG, 0));
        assert_eq!(colors(b"\x1b[38:2:1:4;1m"), (DEF_FG, DEF_BG, BOLD)); // the colon form ends where the colons end
    }

    #[test]
    fn title_is_taken_from_osc() {
        let mut vt = Vt::new(20, 4, 0);
        vt.feed(b"\x1b]0;~/src\x07");
        assert_eq!(vt.title, b"~/src");
        vt.feed(b"\x1b]2;top\x1b\\text");
        assert_eq!(vt.title, b"top");
        vt.feed(b"\x1b]52;c;aGk=\x07");
        assert_eq!(vt.title, b"top");
        assert_eq!(vt.resized(10, 4).title, b"top");
        assert_eq!(vt.line(0).0[0].ch(), 't' as u32);
    }

    #[test]
    fn modes_and_reports() {
        let mut vt = Vt::new(10, 4, 0);
        vt.feed(b"\x1b[?1h\x1b[?2004h\x1b[?25l");
        assert!(vt.app_cursor && vt.bracketed && !vt.cursor_on);
        vt.feed(b"\x1b[?1;2004l\x1b[?25h");
        assert!(!vt.app_cursor && !vt.bracketed && vt.cursor_on);
        vt.feed(b"\x1b[c");
        assert_eq!(&vt.reply[..vt.reply_len], b"\x1b[?6c");
    }
}
