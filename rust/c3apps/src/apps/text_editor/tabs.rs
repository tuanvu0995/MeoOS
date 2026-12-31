//! The open files of one Editor window. The document in front lives in `Doc` itself, as when there was only one;
//! the others wait in `Doc::others`, and switching exchanges them. Each keeps its own text, carets, undo steps,
//! scroll position and language.

use super::*;

/// The most files one window holds.
const MAX_TABS: usize = 16;
/// The most text one window holds in all: with line numbers and undo steps a text takes up to twice its size.
const MAX_OPEN_TEXT: usize = 64 << 20;
const TAB_H: i32 = 22;
const TAB_PAD: i32 = 12;

/// A document that is not in front.
pub(super) struct Tab {
    ed: Editor,
    path: String,
    lossy: bool,
    eol: Eol,
}

fn title(path: &str, dirty: bool) -> String {
    let name = if path.is_empty() { "Untitled" } else { fs::file_name(path) };
    format!("{}{}", name, if dirty { " *" } else { "" })
}

impl Doc {
    pub(super) fn count(&self) -> usize {
        self.others.len() + 1
    }

    fn take_front(&mut self) -> Tab {
        let mut ed = Editor::new();
        ed.allow_carets();
        ed.line_numbers = false;
        (ed.wrap, ed.colors) = (self.ed.wrap, self.ed.colors);
        Tab {
            ed: core::mem::replace(&mut self.ed, ed),
            path: core::mem::take(&mut self.path),
            lossy: core::mem::take(&mut self.lossy),
            eol: core::mem::replace(&mut self.eol, Eol::Lf),
        }
    }

    /// `tab` comes to the front, with the window's view settings.
    fn put_front(&mut self, tab: Tab) {
        let (wrap, colors) = (self.ed.wrap, self.ed.colors);
        (self.ed, self.path, self.lossy, self.eol) = (tab.ed, tab.path, tab.lossy, tab.eol);
        (self.ed.wrap, self.ed.colors) = (wrap, colors);
        self.front_changed();
    }

    fn front_changed(&mut self) {
        self.search.found = None;
        self.search.focus_text = true;
        self.picking = false;
        self.status.clear();
        self.status_err = false;
    }

    /// Bring the tab at `i`, counted from the left, to the front.
    pub(super) fn switch(&mut self, i: usize) {
        if i == self.at || i >= self.count() {
            return;
        }
        let front = self.take_front();
        self.others.insert(self.at, front);
        let next = self.others.remove(i);
        self.at = i;
        self.put_front(next);
    }

    /// Step to the next tab, or the one before, going round.
    pub(super) fn step_tab(&mut self, forward: bool) {
        let n = self.count();
        self.switch((self.at + if forward { 1 } else { n - 1 }) % n);
    }

    /// A new, empty document to the right of this one. False when there are as many as a window holds.
    pub(super) fn new_tab(&mut self) -> bool {
        if self.count() >= MAX_TABS {
            self.fail(format!("No more than {} tabs: close one first", MAX_TABS));
            return false;
        }
        let front = self.take_front();
        self.others.insert(self.at, front);
        self.at += 1;
        self.front_changed();
        true
    }

    /// Take the document in front away, with whatever it holds; the one to its right comes, else the one to its
    /// left. False when it is the only one: the window goes instead.
    pub(super) fn close_tab(&mut self) -> bool {
        if self.others.is_empty() {
            return false;
        }
        let i = self.at.min(self.others.len() - 1);
        let next = self.others.remove(i);
        self.at = i;
        self.put_front(next);
        true
    }

    /// Where `path` really leads, so that a link and what it names are one file.
    fn real(path: &str) -> String {
        fs::canonicalize(path).unwrap_or_else(|_| String::from(path))
    }

    /// The tab behind the front one that holds the file `path` leads to, counted among `others`.
    pub(super) fn other_holding(&self, path: &str) -> Option<usize> {
        let real = Self::real(path);
        self.others.iter().position(|t| !t.path.is_empty() && Self::real(&t.path) == real)
    }

    /// Is `path`, or the file it links to, what the front tab has open?
    pub(super) fn holds(&self, path: &str) -> bool {
        !self.path.is_empty() && Self::real(&self.path) == Self::real(path)
    }

    /// Is the file of the tab `i` of `others` changed there and not saved?
    pub(super) fn other_is_unsaved(&self, i: usize) -> bool {
        self.others[i].ed.dirty
    }

    /// Take the tab `i` of `others` away: its file has just been written from the front one.
    pub(super) fn drop_other(&mut self, i: usize) {
        self.others.remove(i);
        if i < self.at {
            self.at -= 1;
        }
    }

    /// Open the files that have come with a launch, once no question and no chooser is up.
    pub(super) fn open_pending(&mut self) {
        if self.modal != Modal::None || self.pending.is_empty() {
            return;
        }
        for path in core::mem::take(&mut self.pending) {
            if let Err(m) = self.open_tab(&path) {
                self.fail(m);
            }
        }
    }

    /// Open `path` in a tab: that which has it already, the empty one in front, or a new one.
    pub(super) fn open_tab(&mut self, path: &str) -> Result<(), String> {
        let real = Self::real(path);
        let same = |other: &str| !other.is_empty() && Self::real(other) == real;
        if same(&self.path) {
            return Ok(());
        }
        if let Some(i) = self.others.iter().position(|t| same(&t.path)) {
            self.switch(if i < self.at { i } else { i + 1 });
            return Ok(());
        }
        let empty = self.path.is_empty() && !self.ed.dirty && self.ed.text.is_empty();
        let held: usize = self.others.iter().map(|t| t.ed.text.len()).sum::<usize>() + self.ed.text.len();
        let size = fs::followed_metadata(path).map_or(0, |m| (m.size as usize).min(MAX_FILE));
        if held + size > MAX_OPEN_TEXT {
            return Err(format!("Not enough memory to open {}: close a tab first", fs::file_name(path)));
        }
        let before = self.at;
        if !empty && !self.new_tab() {
            return Ok(()); // the status bar says why
        }
        let opened = self.load(path);
        if opened.is_err() && !empty {
            self.close_tab();
            self.switch(before);
        }
        opened
    }

    /// The first tab with unsaved changes besides the one in front.
    pub(super) fn unsaved_behind(&self) -> Option<usize> {
        let i = self.others.iter().position(|t| t.ed.dirty)?;
        Some(if i < self.at { i } else { i + 1 })
    }

    /// What keeps the window open when the system wants it closed; `None` when nothing is unsaved.
    pub(super) fn unsaved_text(&self) -> Option<String> {
        let behind = self.others.iter().filter(|t| t.ed.dirty).count();
        match (self.ed.dirty, behind) {
            (false, 0) => None,
            (true, 0) => Some(format!("\"{}\" has unsaved changes", title(&self.path, false))),
            _ => Some(format!("{} documents have unsaved changes", behind + self.ed.dirty as usize)),
        }
    }

    /// The tabs, under the title bar, once there are two. A click brings one to the front.
    pub(super) fn tab_bar(&mut self, ui: &mut Ui) {
        if self.others.is_empty() {
            return;
        }
        let width = ui.width_available();
        let r = ui.place(width, TAB_H + theme::BORDER);
        ui.canvas().fill(r.x, r.y, r.w, TAB_H, theme::bar_bg());
        ui.canvas().fill(r.x, r.y + TAB_H, r.w, theme::BORDER, theme::line());
        let mut names: Vec<String> = self.others.iter().map(|t| title(&t.path, t.ed.dirty)).collect();
        names.insert(self.at, title(&self.path, self.ed.dirty));
        // as wide as their names, narrower together when the window is too small for that
        let most = r.w / names.len() as i32;
        let mut x = r.x;
        let mut clicked = None;
        for (i, name) in names.iter().enumerate() {
            let w = (text_width(Font::Small, name) + 2 * TAB_PAD).min(most);
            let area = Rect { x, y: r.y, w, h: TAB_H };
            let front = i == self.at;
            if front {
                ui.canvas().fill(x, r.y, w, TAB_H, theme::bg());
                ui.canvas().fill(x, r.y, w, theme::TAB_MARK, theme::accent_line());
            }
            let shown = ui::fit_text(Font::Small, name, w - TAB_PAD);
            let y = r.y + (TAB_H - font_height(Font::Small)) / 2;
            ui.canvas().text(Font::Small, x + (w - text_width(Font::Small, &shown)) / 2, y, &shown, if front { theme::fg() } else { theme::text2() });
            ui.canvas().fill(x + w - theme::BORDER, r.y, theme::BORDER, TAB_H, theme::line());
            if ui.area(area).clicked && self.modal == Modal::None {
                clicked = Some(i);
            }
            x += w;
        }
        if let Some(i) = clicked {
            self.switch(i);
            ui.request_frame();
        }
    }
}
