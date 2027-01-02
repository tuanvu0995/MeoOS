//! Terminal: the MeoOS shell in a window.
//!
//! A pty (include/pty.h) carries the session: what the shell prints is parsed by `terminal_vt` into a
//! character grid, and this file draws the grid in the system font and turns key presses into the
//! bytes a terminal sends. Only the rows that changed are drawn; when the screen scrolls, the pixels
//! are moved instead of drawn again. Look: docs/ui/design-system.md, section 9 "Terminal".

use super::terminal_vt::{Cell, Vt, BOLD, DEF_BG, DEF_FG, PAD, REVERSE, UNDERLINE, WIDE, WIDE_REST};
use meokit::gfx::{self, Font, Surface};
use crate::pty::Pty;
use meokit::sys;
use meokit::sys::win::*;
use meokit::theme_tokens as tk;
use meokit::ui::theme;
use meokit::win::{self, Event, Opts, Pointer};
use core::ffi::c_int;
use alloc::string::String;
use alloc::vec::Vec;

extern "C" {
    fn win_present_rect(id: c_int, x: c_int, y: c_int, w: c_int, h: c_int);
    fn win_set_resizable(id: c_int);
}

/// The window, drawn in real pixels at every interface size (docs/graphics/ui-scale.md): the grid is laid out in logical
/// pixels, and the drawing library puts the glyphs of the size into it. Dropping it closes the window.
struct Window(i32);

impl Window {
    fn create(title: &str, w: i32, h: i32) -> Option<Window> {
        win::create(&Opts { title, size: (w, h), ..Opts::default() }).map(Window)
    }
    fn id(&self) -> i32 {
        self.0
    }
    fn present_rect(&self, x: i32, y: i32, w: i32, h: i32) {
        unsafe { win_present_rect(self.0, x, y, w, h) }
    }
    /// Allow maximize: `EV_RESIZE` is handled.
    fn set_resizable(&self) {
        unsafe { win_set_resizable(self.0) }
    }
}

impl Drop for Window {
    fn drop(&mut self) {
        win::close(self.0);
    }
}

// ---- layout: every size is a design token ----
const COLS: usize = 80;
const ROWS: usize = 24;
/// One character cell: the body face of the system font.
const CW: usize = tk::DS_CELL_W as usize;
const CH: usize = tk::DS_LINE_H as usize;
/// Space between the window edge and the character grid.
// the window frame is drawn over the outermost pixel column of the client area on each side
const PAD_X: usize = (tk::DS_BORDER + tk::DS_SP4) as usize;
const PAD_Y: usize = tk::DS_SP2 as usize;
/// The block caret is one cell wide and this high, centred in the line.
const CARET_H: usize = tk::DS_TERM_CARET_H as usize;
const SCROLLBACK: usize = 500;
/// A press that moves less than this far is a click and selects nothing.
const DRAG_SLOP: i32 = 4;
/// The smallest grid the window can be dragged to.
const MIN_COLS: usize = 20;
const MIN_ROWS: usize = 4;
/// The tab strip and the line under it. It is there only with two tabs or more.
const TAB_STRIP: usize = (tk::DS_TAB_H + tk::DS_BORDER) as usize;
/// The size of the icons in the strip ("close", "plus").
const ICON: i32 = 10;
/// The cell with the "plus" after the last tab.
const TAB_NEW_W: i32 = tk::DS_TAB_H;
/// As many tabs as the system has ptys (PTY_MAX in include/pty.h).
const TABS_MAX: usize = 4;
/// Characters of a title that are shown.
const TITLE_MAX: usize = 24;

// ---- palettes: design tokens only ----
struct Palette {
    bg: u32,
    fg: u32,
    /// Caret of a window without the keyboard focus.
    idle_caret: u32,
    /// Selected text: fill and text.
    select: u32,
    on_select: u32,
    /// Scroll bar, shown while the view is scrolled back: track, thumb, thumb under the pointer.
    track: u32,
    thumb: u32,
    thumb_hot: u32,
    /// ANSI colors 0-7. The bright variants 9-15 are the same colors: bold is the only emphasis.
    ansi: [u32; 8],
    /// Color 8, bright black, has a value of its own: programs write hints and suggestions in it, which
    /// must be readable, which black (the line color) is not.
    bright_black: u32,
    /// Tab strip (its fill is `track`, its lines `thumb`): the mark of the shown tab, the tab under the
    /// pointer, the text of the other tabs.
    mark: u32,
    hover: u32,
    dim: u32,
}

static DARK: Palette = Palette {
    bg: tk::DS_DARK_BG,
    fg: tk::DS_DARK_TEXT,
    idle_caret: tk::DS_DARK_LINE,
    select: tk::DS_PINK,
    on_select: tk::DS_DARK_ON_ACCENT,
    track: tk::DS_DARK_SURFACE,
    thumb: tk::DS_DARK_LINE,
    thumb_hot: tk::DS_DARK_DIM,
    bright_black: tk::DS_DARK_TERM_BRIGHT_BLACK,
    mark: tk::DS_DARK_TEXT_PINK,
    hover: tk::DS_DARK_HOVER,
    dim: tk::DS_DARK_DIM,
    ansi: [
        tk::DS_DARK_LINE, tk::DS_DARK_TEXT_RED, tk::DS_DARK_TEXT_GREEN, tk::DS_DARK_TEXT_YELLOW,
        tk::DS_DARK_TEXT_BLUE, tk::DS_DARK_TEXT_PINK, tk::DS_DARK_TEXT_TEAL, tk::DS_DARK_TEXT,
    ],
};

static LIGHT: Palette = Palette {
    bg: tk::DS_LIGHT_BG,
    fg: tk::DS_LIGHT_TEXT,
    idle_caret: tk::DS_LIGHT_LINE,
    select: tk::DS_PINK,
    on_select: tk::DS_LIGHT_ON_ACCENT,
    track: tk::DS_LIGHT_SURFACE,
    thumb: tk::DS_LIGHT_LINE,
    thumb_hot: tk::DS_LIGHT_DIM,
    bright_black: tk::DS_LIGHT_TERM_BRIGHT_BLACK,
    mark: tk::DS_LIGHT_TEXT_PINK,
    hover: tk::DS_LIGHT_HOVER,
    dim: tk::DS_LIGHT_DIM,
    ansi: [
        tk::DS_LIGHT_LINE, tk::DS_LIGHT_TEXT_RED, tk::DS_LIGHT_TEXT_GREEN, tk::DS_LIGHT_TEXT_YELLOW,
        tk::DS_LIGHT_TEXT_BLUE, tk::DS_LIGHT_TEXT_PINK, tk::DS_LIGHT_TEXT_TEAL, tk::DS_LIGHT_TEXT,
    ],
};

/// The palette of the current system theme (setting `ui.dark`).
fn theme() -> &'static Palette {
    if theme::is_dark() { &DARK } else { &LIGHT }
}

/// How one cell is drawn. Cells that are equal next to each other are drawn as one piece of text.
#[derive(Clone, Copy, PartialEq)]
struct Look {
    fg: u32,
    bg: u32,
    bold: bool,
    underline: bool,
    /// Fill of the block caret, if it is on this cell.
    caret: Option<u32>,
}

/// A place in the text: line (0 = top of the live screen, negative = scrollback) and column.
type Point = (isize, usize);

/// One tab: a shell session and what is shown of it. Dropping it hangs the session up.
struct Session {
    pty: Pty,
    vt: Vt,
    /// Lines the view is scrolled back (0 = the live screen).
    view: usize,
    /// Trackpad scrolling not yet a whole line, in pixels.
    scroll_rem: i32,
    /// Selected text, from where the mouse went down to where it is (either order).
    sel: Option<(Point, Point)>,
    /// Keys the session has not taken yet (its key buffer is small; a paste can be large).
    pending: Vec<u8>,
    sent: bool,
    /// Shown on the tab unless the program set a title.
    number: usize,
}

impl Session {
    /// A new shell on a grid of that size; None when no pty is free.
    fn open(cols: usize, rows: usize, number: usize) -> Option<Session> {
        let pty = Pty::open()?;
        Some(Session { pty, vt: Vt::new(cols, rows, SCROLLBACK), view: 0, scroll_rem: 0, sel: None, pending: Vec::new(), sent: false, number })
    }

    /// Start the shell, in `dir` if there is one, else in the home folder.
    fn start(&self, dir: Option<&str>) -> bool {
        self.pty.set_size(self.vt.cols, self.vt.rows);
        match dir {
            Some(dir) => self.pty.spawn_shell_in(dir),
            None => self.pty.spawn_shell(),
        }
    }

    fn title(&self) -> String {
        let text = String::from_utf8_lossy(&self.vt.title);
        let t: String = text.chars().filter(|&c| !c.is_control() && c != char::REPLACEMENT_CHARACTER).collect();
        if t.is_empty() { alloc::format!("shell {}", self.number) } else { keep_end(&t, TITLE_MAX) }
    }

    fn resize(&mut self, cols: usize, rows: usize) {
        if cols != self.vt.cols || rows != self.vt.rows {
            self.vt = self.vt.resized(cols, rows);
            self.pty.set_size(cols, rows);
        }
        self.view = 0;
        self.sel = None;
    }

    /// Take what the session printed. None: it has ended. Otherwise whether there was anything.
    fn read(&mut self, buf: &mut [u8], mut timeout: u32) -> Option<bool> {
        let mut total = 0;
        while total < 32 * 1024 {
            match self.pty.read(buf, timeout)? {
                0 => break,
                n => {
                    self.sel = None; // the text moves under a selection: drop it
                    self.vt.feed(&buf[..n]);
                    total += n;
                }
            }
            timeout = 0;
            if self.vt.reply_len != 0 {
                let r = self.vt.reply;
                let n = core::mem::take(&mut self.vt.reply_len);
                self.pty.write(&r[..n]);
            }
        }
        Some(total != 0)
    }

    fn flush_pending(&mut self) {
        if !self.pending.is_empty() {
            let n = self.pty.write(&self.pending);
            self.pending.drain(..n);
        }
    }
}

/// The window. It dereferences to the session of the tab that is shown.
struct Term {
    win: Window,
    tabs: Vec<Session>,
    /// The tab that is shown.
    cur: usize,
    /// Tabs opened so far, for their numbers.
    opened: usize,
    /// The tab under the pointer.
    hover: Option<Hit>,
    /// The tab strip has to be drawn again.
    strip: bool,
    focused: bool,
    /// The cursor as it was last drawn (column, row, color), to redraw only when it changes.
    cursor_drawn: Option<(usize, usize, u32)>,
    /// The selection as it was last drawn.
    sel_drawn: Option<(Point, Point)>,
    /// The left button is down: where it went down.
    drag: Option<Point>,
    /// The same place in pixels: a hand that moves a little in a click selects nothing.
    press_at: (i32, i32),
    /// Draw everything: first frame, new size, new theme.
    full: bool,
    palette: &'static Palette,
    /// Size of the window's client area, from the last `fit`.
    size: (i32, i32),
    /// The scroll bar as it was last drawn: top and length of the thumb, and whether it was hot.
    bar_drawn: Option<(i32, i32, bool)>,
    /// The pointer is on the thumb.
    bar_hot: bool,
    /// The thumb is being dragged: where in the thumb the pointer took it.
    bar_grab: Option<i32>,
    /// The display server was asked for the I-beam over the window.
    ibeam: bool,
}

impl core::ops::Deref for Term {
    type Target = Session;
    fn deref(&self) -> &Session {
        &self.tabs[self.cur]
    }
}

impl core::ops::DerefMut for Term {
    fn deref_mut(&mut self) -> &mut Session {
        &mut self.tabs[self.cur]
    }
}

/// What of the tab strip is at a point.
#[derive(Clone, Copy, PartialEq)]
enum Hit {
    Tab(usize),
    Close(usize),
    New,
}

impl Term {
    fn send(&mut self, data: &[u8]) {
        let n = if self.pending.is_empty() { self.pty.write(data) } else { 0 };
        self.pending.extend_from_slice(&data[n..]);
        self.sent = true;
        if self.view != 0 {
            self.view = 0;
            self.full = true;
        }
    }

    /// Height of the tab strip as it is now.
    fn strip_h(&self) -> usize {
        if self.tabs.len() > 1 { TAB_STRIP } else { 0 }
    }

    /// Where the first row of text starts.
    fn top(&self) -> usize {
        self.strip_h() + PAD_Y
    }

    /// Cells that fit the window with this many tabs.
    fn grid(&self, tabs: usize) -> (usize, usize) {
        let strip = if tabs > 1 { TAB_STRIP } else { 0 };
        let cols = ((self.size.0.max(0) as usize).saturating_sub(2 * PAD_X) / CW).max(2);
        let rows = ((self.size.1.max(0) as usize).saturating_sub(strip + 2 * PAD_Y) / CH).clamp(2, 64);
        (cols, rows)
    }

    /// Fit every tab to the window and the strip: after a resize, and when the strip comes or goes.
    fn layout(&mut self) {
        let (cols, rows) = self.grid(self.tabs.len());
        self.tabs.iter_mut().for_each(|s| s.resize(cols, rows));
        self.drag = None;
        self.bar_grab = None;
        self.full = true;
    }

    /// Show another tab.
    fn select(&mut self, i: usize) {
        if i != self.cur && i < self.tabs.len() {
            self.cur = i;
            self.drag = None;
            self.bar_grab = None;
            self.bar_hot = false;
            self.full = true;
        }
    }

    /// Open a tab with a shell of its own. Nothing happens when all ptys are in use.
    fn new_tab(&mut self) {
        // the size it will have: the new shell must not see another one first
        let (cols, rows) = self.grid(self.tabs.len() + 1);
        if let Some(s) = Session::open(cols, rows, self.opened + 1) {
            if s.start(None) {
                self.opened += 1;
                self.tabs.push(s);
                self.select(self.tabs.len() - 1);
                self.layout();
            }
        }
    }

    /// Close a tab, hanging its session up. Returns false when it was the last one: the window goes too.
    fn close_tab(&mut self, i: usize) -> bool {
        if self.tabs.len() == 1 || i >= self.tabs.len() {
            return self.tabs.len() > 1;
        }
        self.tabs.remove(i);
        if self.cur > i || self.cur == self.tabs.len() {
            self.cur -= 1;
        }
        self.hover = None;
        self.layout();
        true
    }

    /// Where the tabs are: the width of each. They share the strip evenly when they do not fit.
    fn tab_widths(&self) -> Vec<i32> {
        let mut widths: Vec<i32> =
            self.tabs.iter().map(|s| gfx::text_width(Font::Small, &s.title()) + 2 * tk::DS_TAB_PAD).collect();
        let n = widths.len() as i32;
        let room = self.size.0 - 2 * tk::DS_BORDER - TAB_NEW_W - n * tk::DS_BORDER;
        if widths.iter().sum::<i32>() > room {
            widths.iter_mut().for_each(|w| *w = (room / n).max(1));
        }
        widths
    }

    fn hit(&self, x: i32, y: i32) -> Option<Hit> {
        if y < 0 || y >= self.strip_h() as i32 {
            return None;
        }
        let mut left = tk::DS_BORDER;
        for (i, w) in self.tab_widths().into_iter().enumerate() {
            if x >= left && x < left + w {
                // the close mark stands in the right padding of the tab under the pointer
                let close = self.tabs.len() > 1 && x >= left + w - tk::DS_TAB_PAD;
                return Some(if close { Hit::Close(i) } else { Hit::Tab(i) });
            }
            left += w + tk::DS_BORDER;
        }
        (self.tabs.len() < TABS_MAX && x >= left && x < left + TAB_NEW_W).then_some(Hit::New)
    }

    /// The strip of the design (docs/ui/design-system.md, "Tab strip"): 22 high and a 1 px line, the shown
    /// tab on BG with a mark on top.
    fn draw_strip(&self, surf: &mut Surface) {
        let p = self.palette;
        let (h, line) = (tk::DS_TAB_H, tk::DS_BORDER);
        surf.fill(0, 0, surf.w, h, p.track);
        let ty = (h - gfx::font_height(Font::Small)) / 2;
        let mut x = tk::DS_BORDER;
        for (i, w) in self.tab_widths().into_iter().enumerate() {
            let active = i == self.cur;
            let hot = matches!(self.hover, Some(Hit::Tab(t) | Hit::Close(t)) if t == i);
            if active {
                surf.fill(x, 0, w, h, p.bg);
                surf.fill(x, 0, w, tk::DS_TAB_MARK, p.mark);
            } else if hot {
                surf.fill(x, 0, w, h, p.hover);
            }
            let color = if active || hot { p.fg } else { p.dim };
            surf.clip(x, 0, w - tk::DS_TAB_PAD, h);
            let room = ((w - 2 * tk::DS_TAB_PAD).max(0) / tk::DS_SMALL_CELL_W) as usize;
            surf.text(Font::Small, x + tk::DS_TAB_PAD, ty, &keep_end(&self.tabs[i].title(), room), color);
            surf.clip_reset();
            if hot && self.tabs.len() > 1 {
                let c = if self.hover == Some(Hit::Close(i)) { p.fg } else { p.dim };
                surf.icon10("close", x + w - tk::DS_TAB_PAD + (tk::DS_TAB_PAD - ICON) / 2, (h - ICON) / 2, c);
            }
            surf.fill(x + w, 0, line, h, p.thumb);
            x += w + line;
        }
        if self.tabs.len() < TABS_MAX {
            if self.hover == Some(Hit::New) {
                surf.fill(x, 0, TAB_NEW_W, h, p.hover);
            }
            surf.icon10("plus", x + (TAB_NEW_W - ICON) / 2, (h - ICON) / 2, p.dim);
        }
        // the line runs across the whole window, under the shown tab too
        surf.fill(0, h, surf.w, line, p.thumb);
    }

    fn scroll_view(&mut self, lines: i32) {
        let v = (self.view as i32 + lines).clamp(0, self.vt.hist as i32) as usize;
        if v != self.view {
            self.view = v;
            self.full = true;
        }
    }

    fn key(&mut self, e: &Event) {
        let (ctrl, shift) = (e.mods & MOD_CTRL != 0, e.mods & MOD_SHIFT != 0);
        let page = self.vt.rows as i32 - 1;
        let n = self.tabs.len();
        // Leader works as Cmd does on a Mac: copy, paste and a new tab. Ctrl stays the shell's, so that
        // Ctrl+C still interrupts and Leader with another key sends nothing.
        if e.mods & MOD_LEADER != 0 {
            match u8::try_from(e.key).unwrap_or(0) {
                b'c' => self.copy(),
                b'v' => self.paste(),
                b't' => self.new_tab(),
                _ => {}
            }
            return;
        }
        match e.key {
            k if ctrl && shift && k == b't' as u32 => self.new_tab(),
            WK_PGUP if ctrl && !shift => self.select((self.cur + n - 1) % n),
            WK_PGDN if ctrl && !shift => self.select((self.cur + 1) % n),
            WK_PGUP if shift => self.scroll_view(page),
            WK_PGDN if shift => self.scroll_view(-page),
            WK_ENTER => self.send(b"\r"),
            WK_BACKSPACE => self.send(b"\x7f"),
            WK_TAB if shift => self.send(b"\x1b[Z"), // back tab, as other terminals send it
            WK_TAB => self.send(b"\t"),
            WK_ESC => self.send(b"\x1b"),
            WK_UP => self.cursor_key(b'A', e.mods),
            WK_DOWN => self.cursor_key(b'B', e.mods),
            WK_RIGHT => self.cursor_key(b'C', e.mods),
            WK_LEFT => self.cursor_key(b'D', e.mods),
            WK_HOME => self.cursor_key(b'H', e.mods),
            WK_END => self.cursor_key(b'F', e.mods),
            WK_INSERT => self.tilde_key(2, e.mods),
            WK_DELETE => self.tilde_key(3, e.mods),
            WK_PGUP => self.tilde_key(5, e.mods),
            WK_PGDN => self.tilde_key(6, e.mods),
            k if ctrl && shift && k == b'v' as u32 => self.paste(),
            WK_PASTE => self.paste(), // from the clipboard history
            k if ctrl && shift && k == b'c' as u32 => self.copy(),
            // Ctrl+letter is the control character: Ctrl+C = 3, Ctrl+D = 4, Ctrl+[ = ESC ...
            k if ctrl && (0x40..0x80).contains(&(k & !0x20)) => self.send(&[(k & 0x1F) as u8]),
            k if ctrl && k == b' ' as u32 => self.send(&[0]),
            _ => {}
        }
    }

    /// The character cell under a point of the window, as a place in the text.
    fn point_at(&self, x: i32, y: i32) -> Point {
        let cell = |v: i32, pad: usize, size: usize, n: usize| ((v.max(pad as i32) as usize - pad) / size).min(n - 1);
        (cell(y, self.top(), CH, self.vt.rows) as isize - self.view as isize, cell(x, PAD_X, CW, self.vt.cols))
    }

    /// The selection in reading order.
    fn sel_ordered(&self) -> Option<(Point, Point)> {
        self.sel.map(|(a, b)| if a <= b { (a, b) } else { (b, a) })
    }

    /// The selected columns [from, to) of a line.
    fn sel_cols(&self, line: isize) -> (usize, usize) {
        match self.sel_ordered() {
            Some((a, b)) if line >= a.0 && line <= b.0 => {
                (if line == a.0 { a.1 } else { 0 }, if line == b.0 { b.1 + 1 } else { self.vt.cols })
            }
            _ => (0, 0),
        }
    }

    /// The selected text: lines that were wrapped at the right edge come out as one line, and
    /// spaces at the end of a line are left out.
    fn selection_text(&self) -> String {
        let mut out = String::new();
        let Some((a, b)) = self.sel_ordered() else { return out };
        for l in a.0..=b.0 {
            let (cells, wrapped) = self.vt.line(l);
            let (from, mut to) = self.sel_cols(l);
            let joined = wrapped && l != b.0;
            while !joined && to > from && cells[to - 1].ch() == ' ' as u32 {
                to -= 1;
            }
            // one character per cell, as UTF-8; the second cell of a wide character holds none
            let chars = cells[from..to].iter().filter(|c| c.attr() & (WIDE_REST | PAD) == 0);
            out.extend(chars.map(|c| char::from_u32(c.ch()).filter(|ch| !ch.is_control()).unwrap_or(' ')));
            if l != b.0 && !joined {
                out.push('\n');
            }
        }
        out
    }

    fn copy(&mut self) {
        let text = self.selection_text();
        if !text.is_empty() {
            let _ = sys::clipboard_set(&text);
        }
    }

    /// Top and length of the scroll thumb in pixels. None when there is no scroll bar: it is shown only
    /// while the view is scrolled back (and until the button is released after dragging it to the end).
    fn thumb(&self) -> Option<(i32, i32)> {
        if self.view == 0 && self.bar_grab.is_none() {
            return None;
        }
        let (h, rows, hist) = ((self.size.1 - self.strip_h() as i32).max(1) as usize, self.vt.rows, self.vt.hist.max(1));
        let len = (h * rows / (hist + rows)).max(tk::DS_SP6 as usize).min(h);
        let top = (h - len) * (hist - self.view.min(hist)) / hist;
        Some(((self.strip_h() + top) as i32, len as i32))
    }

    /// Is the point on the scroll thumb?
    fn on_thumb(&self, x: i32, y: i32) -> bool {
        x >= self.size.0 - tk::DS_SCROLL_W && self.thumb().map_or(false, |(top, len)| y >= top && y < top + len)
    }

    /// The I-beam over the text, the arrow over the tab strip and the scroll bar.
    fn pointer_shape(&mut self, e: &Event) {
        let on_bar = self.thumb().is_some() && e.x >= self.size.0 - tk::DS_SCROLL_W;
        let ibeam = self.bar_grab.is_none() && (self.drag.is_some() || (e.y >= self.strip_h() as i32 && !on_bar));
        if ibeam != self.ibeam {
            self.ibeam = ibeam;
            win::set_pointer(self.win.id(), if ibeam { Pointer::Text } else { Pointer::Default });
        }
    }

    fn mouse(&mut self, e: &Event) {
        self.pointer_shape(e);
        // the strip, unless a selection or the scroll thumb is being dragged over it
        if self.drag.is_none() && self.bar_grab.is_none() {
            let hit = self.hit(e.x, e.y);
            if hit != self.hover {
                self.hover = hit;
                self.strip = true;
            }
            if e.y < self.strip_h() as i32 {
                if e.kind == EV_DOWN && e.button == 1 {
                    match hit {
                        Some(Hit::Tab(i)) => self.select(i),
                        Some(Hit::New) => self.new_tab(),
                        Some(Hit::Close(i)) => {
                            self.close_tab(i);
                        }
                        None => {}
                    }
                }
                return;
            }
        }
        match e.kind {
            EV_DOWN if e.button == 1 => {
                if self.thumb().is_some() && e.x >= self.size.0 - tk::DS_SCROLL_W {
                    // the scroll bar is not text: take the thumb, or on the track scroll one page
                    // towards the pointer
                    if let Some((top, _)) = self.thumb() {
                        if self.on_thumb(e.x, e.y) {
                            self.bar_grab = Some(e.y - top);
                        } else {
                            let page = self.vt.rows as i32 - 1;
                            self.scroll_view(if e.y < top { page } else { -page });
                        }
                    }
                    return;
                }
                self.sel = None;
                // selecting is for the main screen: a full-screen program redraws under the mouse
                self.press_at = (e.x, e.y);
                self.drag = if self.vt.on_alt { None } else { Some(self.point_at(e.x, e.y)) };
            }
            EV_MOVE => {
                if let (Some(grab), Some((_, len))) = (self.bar_grab, self.thumb()) {
                    // the thumb follows the pointer; its place gives the line the view starts at
                    let (span, hist) = ((self.size.1 - self.strip_h() as i32 - len).max(1), self.vt.hist as i32);
                    let top = (e.y - grab - self.strip_h() as i32).clamp(0, span);
                    let view = (hist - top * hist / span) as usize;
                    if view != self.view {
                        self.view = view;
                        self.full = true;
                    }
                    return;
                }
                self.bar_hot = self.on_thumb(e.x, e.y);
                if let Some(from) = self.drag {
                    let to = self.point_at(e.x, e.y);
                    let far = (e.x - self.press_at.0).abs() >= DRAG_SLOP || (e.y - self.press_at.1).abs() >= DRAG_SLOP;
                    if (to != from && far) || self.sel.is_some() {
                        self.sel = Some((from, to));
                    }
                }
            }
            EV_UP if e.button == 1 => {
                self.drag = None;
                if self.bar_grab.take().is_some() {
                    self.bar_hot = self.on_thumb(e.x, e.y);
                }
            }
            _ => {}
        }
    }

    /// An arrow key, Home or End: ESC [ and the letter, or ESC O and the letter when the program asked for
    /// application cursor keys (full-screen programs do). With Shift, Alt or Ctrl held it is xterm's form
    /// with the modifier as a number, ESC [ 1 ; m letter (Ctrl+Left is ESC [ 1 ; 5 D).
    fn cursor_key(&mut self, letter: u8, mods: u8) {
        match modifier(mods) {
            0 => self.send(&[0x1B, if self.vt.app_cursor { b'O' } else { b'[' }, letter]),
            m => self.send(&[0x1B, b'[', b'1', b';', b'0' + m, letter]),
        }
    }

    /// Insert, Delete, Page Up, Page Down: ESC [ n ~, with a held modifier ESC [ n ; m ~.
    fn tilde_key(&mut self, n: u8, mods: u8) {
        match modifier(mods) {
            0 => self.send(&[0x1B, b'[', b'0' + n, b'~']),
            m => self.send(&[0x1B, b'[', b'0' + n, b';', b'0' + m, b'~']),
        }
    }

    /// The mouse wheel: through the scrollback on the main screen. The alternate screen has none, so
    /// there the wheel moves the program's own view, as arrow keys.
    /// `steps` of a wheel, positive = up; `px`: the same in pixels when it is a trackpad's, else 0.
    fn wheel(&mut self, steps: i32, px: i32) {
        if !self.vt.on_alt {
            if px == 0 {
                return self.scroll_view(steps * 3);
            }
            let total = self.scroll_rem + px;
            self.scroll_rem = total % CH as i32;
            return self.scroll_view(total / CH as i32);
        }
        let lines = steps;
        for _ in 0..lines.unsigned_abs().min(8) * 3 {
            self.cursor_key(if lines > 0 { b'A' } else { b'B' }, 0);
        }
    }

    fn paste(&mut self) {
        let text = sys::clipboard_get();
        // a program that asked for it is told where a paste starts and ends (ESC [ 200 ~ ... ESC [ 201 ~)
        let (start, end): (&[u8], &[u8]) = if self.vt.bracketed { (b"\x1b[200~", b"\x1b[201~") } else { (b"", b"") };
        let mut bytes = Vec::with_capacity(text.len() + start.len() + end.len());
        bytes.extend_from_slice(start);
        bytes.extend(text.bytes().map(|b| if b == b'\n' { b'\r' } else { b }));
        bytes.extend_from_slice(end);
        self.send(&bytes);
    }

    /// The window has a new client area: fit the grids to it and tell the sessions.
    fn fit(&mut self, surf: &Surface) {
        self.size = (surf.w, surf.h);
        self.layout();
    }

    /// How the cell at column `c` of a row looks: colors, selection and caret applied.
    fn look(&self, cell: &Cell, selected: bool, caret: Option<u32>) -> Look {
        let p = self.palette;
        let color = |i: u8, def: u32| match i {
            8 => p.bright_black,
            0..=15 => p.ansi[(i & 7) as usize],
            _ => def,
        };
        let (cfg, cbg, attr) = (cell.fg(), cell.bg(), cell.attr());
        let (mut fg, mut bg) = (color(cfg, p.fg), color(cbg, p.bg));
        if cfg == DEF_FG && cbg != DEF_BG && cbg < 16 && attr & REVERSE == 0 {
            fg = p.bg; // default text on a colored background: keep it readable in both themes
        }
        if attr & REVERSE != 0 {
            core::mem::swap(&mut fg, &mut bg);
        }
        if selected {
            (fg, bg) = (p.on_select, p.select);
        }
        if caret.is_some() {
            fg = p.bg;
        }
        Look { fg, bg, bold: attr & BOLD != 0, underline: attr & UNDERLINE != 0, caret }
    }

    fn draw_row(&self, surf: &mut Surface, r: usize, cursor: Option<(usize, u32)>) {
        const RUN: usize = 64;
        let y = (self.top() + r * CH) as i32;
        let cells = self.vt.view_row(r, self.view);
        let (sel_from, sel_to) = self.sel_cols(r as isize - self.view as isize);
        let look_at = |c: usize| {
            let caret = cursor.and_then(|(cx, fill)| if cx == c { Some(fill) } else { None });
            self.look(&cells[c], c >= sel_from && c < sel_to, caret)
        };
        let mut text = [0u8; RUN * 4]; // a character is at most 4 bytes of UTF-8
        let mut from = 0;
        while from < cells.len() {
            // a run of cells that look the same, as long as the buffer
            let look = look_at(from);
            let (mut to, mut len, mut ink) = (from, 0, false);
            while to < cells.len() && to - from < RUN && look_at(to) == look {
                // what the font cannot draw is a space in the text: its box is drawn below
                let ch = Some(cells[to].ch()).filter(|&cp| has_glyph(cp)).and_then(char::from_u32).unwrap_or(' ');
                len += ch.encode_utf8(&mut text[len..]).len();
                ink |= ch != ' ';
                to += 1;
            }
            let (x, w) = ((PAD_X + from * CW) as i32, ((to - from) * CW) as i32);
            let band = y + ((CH - CARET_H) / 2) as i32; // where the caret is, and a box
            surf.fill(x, y, w, CH as i32, look.bg);
            if let Some(fill) = look.caret {
                surf.fill(x, band, w, CARET_H as i32, fill);
            }
            if ink {
                if let Ok(run) = core::str::from_utf8(&text[..len]) {
                    surf.text(if look.bold { Font::Bold } else { Font::Body }, x, y, run, look.fg);
                }
            }
            for (i, cell) in cells[from..to].iter().enumerate() {
                // a character without a glyph: an empty box as large as the caret, two cells for a wide one
                if cell.attr() & WIDE_REST == 0 && !has_glyph(cell.ch()) {
                    let n = if cell.attr() & WIDE != 0 { 2 } else { 1 };
                    let bx = x + (i * CW) as i32 + tk::DS_BORDER;
                    surf.border(bx, band, (n * CW) as i32 - 2 * tk::DS_BORDER, CARET_H as i32, tk::DS_RADIUS_NONE, tk::DS_BORDER, look.fg);
                }
            }
            if look.underline {
                surf.fill(x, y + CH as i32 - tk::DS_SP1 - tk::DS_BORDER, w, tk::DS_BORDER, look.fg);
            }
            from = to;
        }
    }

    /// Bring the window up to date with the grid. Returns without touching the window if nothing changed.
    fn render(&mut self) {
        let Some(mut surf) = Surface::of_window(self.win.id()) else { return };
        let (rows, cols) = (self.vt.rows, self.vt.cols);
        let pal = theme();
        if !core::ptr::eq(pal, self.palette) {
            self.palette = pal;
            self.full = true;
        }
        let (mut dirty, scrolled) = self.vt.take_dirty();
        if self.view != 0 && scrolled != 0 {
            // new output while reading old text: stay on the same lines
            self.view = (self.view + scrolled).min(self.vt.hist);
            self.full = true;
        }
        if self.view > self.vt.hist {
            // the alternate screen came up while the view was scrolled back: it has no scrollback
            self.view = self.vt.hist;
            self.full = true;
        }
        if self.view != 0 && dirty != 0 {
            self.full = true;
        }
        if self.sel != self.sel_drawn {
            self.sel_drawn = self.sel;
            dirty = !0;
        }
        // where the cursor is to be drawn now
        // (a steady block: a blinking one would redraw the window twice a second for nothing)
        let show = self.view == 0 && self.vt.cursor_on;
        let cursor = if show { Some((self.vt.cx, if self.focused { pal.fg } else { pal.idle_caret })) } else { None };
        let now_cursor = cursor.map(|(x, c)| (x, self.vt.cy, c));
        let mut old_cursor = self.cursor_drawn.map(|c| c.1);
        if self.full {
            surf.fill(0, 0, surf.w, surf.h, pal.bg);
            self.strip = true;
            dirty = !0;
            self.bar_drawn = None;
        } else if scrolled != 0 {
            if scrolled < rows {
                surf.move_rows(self.top() as i32, (self.top() + scrolled * CH) as i32, ((rows - scrolled) * CH) as i32);
                old_cursor = old_cursor.and_then(|r| r.checked_sub(scrolled));
            } else {
                dirty = !0;
            }
        }
        // the cursor is part of its row: draw the row it left and the row it is on
        if now_cursor != self.cursor_drawn || scrolled != 0 {
            if let Some(r) = old_cursor {
                dirty |= 1 << r;
            }
            if show {
                dirty |= 1 << self.vt.cy;
            }
        }
        self.cursor_drawn = now_cursor;
        let (mut first, mut last) = (rows, 0);
        for r in 0..rows {
            if dirty & (1 << r) != 0 {
                self.draw_row(&mut surf, r, if r == self.vt.cy { cursor } else { None });
                first = first.min(r);
                last = r;
            }
        }
        // The scroll bar (docs/ui/design-system.md, "Scroll bar") lies in the right padding, which is as wide
        // as its track, and is shown only while the view is scrolled back.
        let bar = self.thumb().map(|(top, len)| (top, len, self.bar_hot || self.bar_grab.is_some()));
        let bar_x = surf.w - tk::DS_SCROLL_W;
        // (pixels moved for a scroll took a drawn bar with them)
        let bar_changed = bar != self.bar_drawn || (scrolled != 0 && bar.is_some());
        if bar_changed {
            surf.fill(bar_x, self.strip_h() as i32, tk::DS_SCROLL_W, surf.h, if bar.is_some() { pal.track } else { pal.bg });
            if let Some((top, len, hot)) = bar {
                let inset = (tk::DS_SCROLL_W - tk::DS_SCROLL_THUMB) / 2;
                let fill = if hot { pal.thumb_hot } else { pal.thumb };
                surf.rrect(bar_x + inset, top, tk::DS_SCROLL_THUMB, len, tk::DS_SCROLL_THUMB / 2, fill);
            }
            self.bar_drawn = bar;
        }
        let strip = core::mem::replace(&mut self.strip, false);
        if strip && self.tabs.len() > 1 {
            self.draw_strip(&mut surf);
        }
        if core::mem::replace(&mut self.full, false) || scrolled != 0 {
            self.win.present_rect(0, 0, surf.w, surf.h);
            return;
        }
        if first <= last {
            self.win.present_rect(PAD_X as i32, (self.top() + first * CH) as i32, (cols * CW) as i32, ((last - first + 1) * CH) as i32);
        }
        if bar_changed {
            self.win.present_rect(bar_x, 0, tk::DS_SCROLL_W, surf.h);
        }
        if strip {
            self.win.present_rect(0, 0, surf.w, self.strip_h() as i32);
        }
    }
}

/// At most `max` characters of a title. A longer one keeps its end, after "...": of a path that is
/// the part that tells the directories apart.
fn keep_end(title: &str, max: usize) -> String {
    let n = title.chars().count();
    if n <= max {
        return String::from(title);
    }
    let dots = max.min(3);
    let tail = title.chars().skip(n - (max - dots));
    "...".chars().take(dots).chain(tail).collect()
}

/// The number xterm puts into a key's sequence for the modifiers that are held: 1 plus 1 for Shift, 2 for
/// Alt, 4 for Ctrl (2 to 8); 0 when none is held and the short form is sent.
fn modifier(mods: u8) -> u8 {
    let m = (mods & MOD_SHIFT != 0) as u8 + 2 * (mods & MOD_ALT != 0) as u8 + 4 * (mods & MOD_CTRL != 0) as u8;
    if m == 0 { 0 } else { m + 1 }
}

/// Does the system font have a glyph for this character? This is the one place that decides it; what
/// has none is drawn as a box (the font itself would draw a '?', which could not be told from a real one).
/// The bold face shows the body face's line and block characters, so the body face is the one to ask.
/// Wide characters always get the box: the font's glyphs are one cell wide.
fn has_glyph(cp: u32) -> bool {
    gfx::has_glyph(Font::Body, cp) && super::terminal_vt::width(cp) == 1
}

/// How long to sleep in the window's event queue when nothing is going on, given the time since the last
/// key, mouse event or byte of output. The wait ends at once for a window event, so this only bounds how
/// late output shows up that nothing prompted (a background job, a command that prints after a pause):
/// short while things are flowing, then longer in steps, a quarter of a second after a quiet second.
/// An idle Terminal so wakes 4 times a second instead of 25.
///
/// Temporary. No call waits for a window event and for session output at once. The process work brings
/// ppoll() over the window's event queue and the pty (file descriptors, woken by poll_notify()); this
/// function and the timeout then go away and an idle Terminal does not wake at all.
fn idle_wait(quiet_ms: u32) -> u32 {
    match quiet_ms {
        0..=199 => 8,
        200..=499 => 40,
        500..=999 => 100,
        _ => 250,
    }
}

/// `terminal --colors`: a chart of the eight colors and the text attributes, shown before the shell
/// starts. For checking the palettes; the shell has no command that prints escape sequences.
fn color_chart(vt: &mut Vt) {
    use core::fmt::Write;
    const NAMES: [&str; 8] = ["black", "red", "green", "yellow", "blue", "magenta", "cyan", "white"];
    let mut s = String::new();
    for (label, sgr) in [("text", "3"), ("bold", "1;3"), ("back", "4")] {
        let _ = write!(s, "{:<7}", label);
        for (i, name) in NAMES.iter().enumerate() {
            let _ = write!(s, "\x1b[{}{}m{:<8}\x1b[0m", sgr, i, name);
        }
        s.push_str("\r\n");
    }
    s.push_str("       \x1b[1mbold\x1b[0m  \x1b[4munderline\x1b[0m  \x1b[7mreverse\x1b[0m  \x1b[1;4;7mall three\x1b[0m  plain\r\n");
    vt.feed(s.as_bytes());
}

pub fn main(args: Vec<String>) {
    let (w, h) = ((COLS * CW + 2 * PAD_X) as i32, (ROWS * CH + 2 * PAD_Y) as i32);
    let Some(win) = Window::create("Terminal", w, h) else {
        sys::print("no display (is the GUI running? start QEMU with -device ramfb)\n");
        return;
    };
    let Some(first) = Session::open(COLS, ROWS, 1) else {
        sys::print("terminal: no free pty\n");
        return;
    };
    theme::refresh();
    let mut t = Term {
        win,
        tabs: alloc::vec![first],
        cur: 0,
        opened: 1,
        hover: None,
        strip: true,
        focused: true,
        cursor_drawn: None,
        sel_drawn: None,
        drag: None,
        press_at: (0, 0),
        full: true,
        palette: theme(),
        size: (0, 0),
        bar_drawn: None,
        bar_hot: false,
        bar_grab: None,
        ibeam: false,
    };
    if let Some(surf) = Surface::of_window(t.win.id()) {
        t.fit(&surf); // the window may be smaller than asked for on a small screen
    }
    if args.iter().any(|a| a == "--colors") {
        color_chart(&mut t.vt);
    }
    t.win.set_resizable();
    win::set_min_size(t.win.id(), (MIN_COLS * CW + 2 * PAD_X) as i32, (MIN_ROWS * CH + TAB_STRIP + 2 * PAD_Y) as i32);
    // `terminal <folder>`: the first tab starts there (later tabs in home)
    let dir = args.iter().skip(1).find(|a| a.starts_with('/'));
    if !t.start(dir.map(String::as_str)) {
        // no task could be made (too many are running): say so in the window, until it is closed
        sys::print("terminal: cannot start a shell\n");
        t.vt.feed(b"Cannot start a shell: too many programs are running.\r\n");
        t.render();
        while !matches!(win::wait(t.win.id(), WAIT_FOREVER), Err(()) | Ok(Some(Event { kind: EV_CLOSE, .. }))) {}
        return;
    }

    let mut buf = [0u8; 2048];
    let (mut busy, mut last_active, mut last_render) = (false, sys::now_ms(), 0u32);
    'run: loop {
        // 1. Window events. A window event ends the wait at once; session output does not, so the
        //    wait is also how often the pty is looked at (see `idle_wait`).
        let mut wait = if busy || t.tabs.iter().any(|s| !s.pending.is_empty()) { 1 } else { idle_wait(sys::now_ms().wrapping_sub(last_active)) };
        let mut active = false;
        let mut resized = false;
        for _ in 0..32 {
            let ev = match win::wait(t.win.id(), wait) {
                Ok(Some(ev)) => ev,
                Ok(None) => break,
                Err(()) => break 'run,
            };
            wait = 0; // more events of this burst: poll
            active = true;
            match ev.kind {
                EV_CHAR if ev.ch < 0x80 => t.send(&[ev.ch as u8]),
                EV_CHAR => {} // the font and the shell are ASCII only for now
                // Ctrl+Shift+W closes the tab, and with the last one the window
                EV_KEY if ev.down != 0 && ev.key == b'w' as u32 && ev.mods & (MOD_CTRL | MOD_SHIFT) == MOD_CTRL | MOD_SHIFT => {
                    if !t.close_tab(t.cur) {
                        break 'run;
                    }
                }
                EV_KEY if ev.down != 0 => t.key(&ev),
                EV_SCROLL => t.wheel(ev.y, ev.x),
                EV_MOVE | EV_DOWN | EV_UP => t.mouse(&ev),
                EV_FOCUS => {
                    t.bar_hot = false;
                    t.focused = ev.down != 0;
                    let cy = t.vt.cy;
                    t.vt.touch_row(cy);
                }
                // a drag on the window frame sends many: the grid is fitted once, after the burst. Another interface
                // size sends one too, with the new pixels
                EV_RESIZE => resized = true,
                EV_CLOSE => break 'run,
                _ => {}
            }
        }
        if resized {
            if let Some(surf) = Surface::of_window(t.win.id()) {
                t.fit(&surf);
            }
        }
        t.tabs.iter_mut().for_each(Session::flush_pending);

        // 2. Output of the sessions: the hidden tabs are read too, or their programs would stop when
        //    their output buffers are full. After a key press wait a moment for the echo, so it is drawn
        //    at once.
        busy = false;
        let mut i = 0;
        while i < t.tabs.len() {
            let shown = i == t.cur;
            let timeout = if core::mem::take(&mut t.tabs[i].sent) && shown { 5 } else { 0 };
            match t.tabs[i].read(&mut buf, timeout) {
                // the shell ended ("exit"): its tab goes, with the last one the window
                None => {
                    if !t.close_tab(i) {
                        break 'run;
                    }
                    continue;
                }
                Some(got) => {
                    busy |= got;
                    if got && shown {
                        t.drag = None;
                    }
                }
            }
            if core::mem::take(&mut t.tabs[i].vt.title_changed) {
                t.strip = true;
            }
            i += 1;
        }
        let now = sys::now_ms();
        if busy || active {
            last_active = now;
        }

        // 3. Follow the system theme (cheap: one counter is compared).
        theme::refresh();

        // 4. Draw. While output is streaming, at most one frame every 16 ms.
        if !busy || now.wrapping_sub(last_render) >= 16 {
            t.render();
            last_render = now;
        }
    }
    // dropping `t` closes the window and the pty: the session is hung up
}
