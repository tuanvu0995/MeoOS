//! `windows.conf`: one line per sticky note that has been shown, in the order they were last opened (the
//! newest last). A line is the file name followed by `key=value` pairs:
//!
//! ```text
//! sticky-01.md x=40 y=60 size=M color=yellow open=1 pinned=0
//! ```
//!
//! What cannot be read is left out, key by key; a line without a sticky file name is ignored.

use crate::notestore::is_sticky_name;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The paper colors, in the order of the menu.
pub const COLORS: [&str; 6] = ["yellow", "pink", "teal", "green", "blue", "red"];

#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub enum Size {
    S,
    #[default]
    M,
    L,
}

impl Size {
    pub const ALL: [Size; 3] = [Size::S, Size::M, Size::L];
    pub const NAMES: [&'static str; 3] = ["S", "M", "L"];

    /// Width and height of the window in pixels.
    pub fn pixels(self) -> (i32, i32) {
        match self {
            Size::S => (160, 120),
            Size::M => (200, 160),
            Size::L => (260, 220),
        }
    }
    pub fn index(self) -> usize {
        Size::ALL.iter().position(|s| *s == self).unwrap_or(1)
    }
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct StickyState {
    /// File name in `Sticky/`.
    pub name: String,
    /// Where its window was; `None` until it has had one.
    pub pos: Option<(i32, i32)>,
    pub size: Size,
    /// Index into `COLORS`.
    pub color: usize,
    pub open: bool,
    /// Kept for a window level that does not exist yet.
    pub pinned: bool,
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Windows {
    list: Vec<StickyState>,
}

impl Windows {
    pub fn parse(text: &str) -> Windows {
        let mut all = Windows::default();
        for line in text.lines() {
            let mut words = line.split_ascii_whitespace();
            let Some(name) = words.next().filter(|n| is_sticky_name(n)) else { continue };
            if all.get(name).is_some() {
                continue;
            }
            let mut s = StickyState { name: String::from(name), ..Default::default() };
            let (mut x, mut y) = (None, None);
            for (key, value) in words.filter_map(|w| w.split_once('=')) {
                match key {
                    "x" => x = value.parse().ok(),
                    "y" => y = value.parse().ok(),
                    "size" => s.size = Size::NAMES.iter().position(|n| *n == value).map_or(s.size, |i| Size::ALL[i]),
                    "color" => s.color = COLORS.iter().position(|c| *c == value).unwrap_or(s.color),
                    "open" => s.open = value == "1",
                    "pinned" => s.pinned = value == "1",
                    _ => {}
                }
            }
            s.pos = x.zip(y);
            all.list.push(s);
        }
        all
    }

    pub fn to_text(&self) -> String {
        let mut out = String::new();
        for s in &self.list {
            out.push_str(&s.name);
            if let Some((x, y)) = s.pos {
                out.push_str(&format!(" x={x} y={y}"));
            }
            out.push_str(&format!(
                " size={} color={} open={} pinned={}\n",
                Size::NAMES[s.size.index()],
                COLORS[s.color.min(COLORS.len() - 1)],
                s.open as u8,
                s.pinned as u8
            ));
        }
        out
    }

    pub fn get(&self, name: &str) -> Option<&StickyState> {
        self.list.iter().find(|s| s.name == name)
    }
    pub fn get_mut(&mut self, name: &str) -> Option<&mut StickyState> {
        self.list.iter_mut().find(|s| s.name == name)
    }

    /// Mark `name` open and the newest. A sticky not seen before gets the next paper color. At most `cap`
    /// stay open: the ones opened longest ago are hidden.
    pub fn open(&mut self, name: &str, cap: usize) {
        let mut s = match self.list.iter().position(|s| s.name == name) {
            Some(i) => self.list.remove(i),
            None => StickyState { name: String::from(name), color: self.list.len() % COLORS.len(), ..Default::default() },
        };
        s.open = true;
        self.list.push(s);
        let mut room = cap;
        for s in self.list.iter_mut().rev().filter(|s| s.open) {
            if room == 0 {
                s.open = false;
            } else {
                room -= 1;
            }
        }
    }
    pub fn close(&mut self, name: &str) {
        if let Some(s) = self.get_mut(name) {
            s.open = false;
        }
    }
    pub fn remove(&mut self, name: &str) {
        self.list.retain(|s| s.name != name);
    }
    /// The open stickies, the one opened longest ago first.
    pub fn open_names(&self) -> Vec<String> {
        self.list.iter().filter(|s| s.open).map(|s| s.name.clone()).collect()
    }
    /// Forget the stickies whose files are gone.
    pub fn keep_only(&mut self, names: &[String]) {
        self.list.retain(|s| names.contains(&s.name));
    }
}
