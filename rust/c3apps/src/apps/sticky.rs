//! Sticky Notes: small windows without a title bar, one per note of `<home>/Notes/Sticky`, all of one
//! process, which sleeps until any of them has something (`win::wait_any`). The options of a sticky are a
//! menu in one more window of the same kind, beside it. A window's strip (new, menu, close) shows while the window has the focus and drags it. The window state is kept in
//! `windows.conf` (src/notestate). Text is saved as in Notes: a second after the last change and at once when
//! the window is left.
//!
//! `stickynotes` shows the open stickies, or a new one. `stickynotes --open sticky-07.md` shows that one as well.
//! `stickynotes --restore` (for login) shows the open ones without taking the focus, or nothing. While a sticky
//! is open the app is a login item (src/loginitems.rs); closing the last one by hand takes it out again. A
//! close request from the system (sign out, power off) leaves both the sticky and the item.

use crate::notestate::other_tasks;
use crate::loginitems;
use crate::notestate::{load_windows, save_windows, Autosave, Size, Windows};
use crate::notestore::{is_sticky_name, Fingerprint, KernelFs, Store, STICKY};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::c_int;
use meokit::editor::Editor;
use meokit::gfx::{text_width, Color, Font};
use meokit::ui::{self, key, theme, StripEvent, Ui, FILL};
use meokit::{fs, sandbox, sys, win};

/// The name of this program in the login items.
const APP: &str = "stickynotes";

/// Stickies on screen at once: the windows one app may have (`MAX_WIN_APP` in gui/compositor.c), less one
/// kept for the options menu.
pub const MAX_OPEN: usize = 7;
/// A press on "dots" this soon after the menu closed by losing the focus was the press that closed it.
const REOPEN_GUARD_MS: u32 = 700;

/// Text on the paper, and the one paper that is not an accent of the theme. Both themes use them.
/// Where the text of a sticky starts: left of it, and below the strip (design: x 8 from the window's edge).
const TEXT_PAD: (i32, i32) = (theme::CELL_PAD - theme::BORDER, theme::SP2 - theme::BORDER);
const INK: Color = 0xFF2B_303B;
const RED_PAPER: Color = 0xFFD9_828A;

extern "C" {
    fn getpid() -> c_int;
}

/// In the order of `notestate::COLORS`.
fn papers() -> [Color; 6] {
    [theme::yellow(), theme::pink(), theme::teal(), theme::green(), theme::blue(), RED_PAPER]
}

/// A second `stickynotes` takes over from a running one, so that there is one process and no protocol between
/// them. The old one has saved: it saves when its window loses the focus, which whoever starts the new one
/// took from it.
fn end_others() {
    let me = unsafe { getpid() };
    let Ok(tasks) = fs::read_to_string("/proc/tasks") else { return };
    for pid in other_tasks(&tasks, APP, me) {
        sys::kill_task(pid);
    }
    // the display server takes the old windows away on its next turn
    sys::sleep_ms(50);
}

/// What all the stickies share.
struct Shared {
    store: Store<KernelFs>,
    home: String,
    windows: Windows,
    /// The "+" of a sticky was pressed: its name.
    new_after: Option<String>,
    /// The "dots" of a sticky were pressed: its name.
    menu_wanted: Option<String>,
    /// The sticky whose options menu is open.
    menu_of: Option<String>,
    choice: Option<Choice>,
}

/// One sticky on screen.
struct Sticky {
    win: i32,
    name: String,
    path: String,
    editor: Editor,
    seen: Fingerprint,
    autosave: Autosave,
    was_focused: bool,
}

/// The strip is the paper, an eighth darker.
fn shade(c: Color) -> Color {
    let part = |shift: u32| (((c >> shift) & 0xFF) * 7 / 8) << shift;
    0xFF00_0000 | part(16) | part(8) | part(0)
}

/// What was chosen in the options menu.
#[derive(Clone, Copy)]
enum Choice {
    Color(usize),
    Size(Size),
    ToNotes,
    ToTrash,
}

fn new_editor(text: &str) -> Editor {
    let mut e = Editor::with_text(text);
    e.line_numbers = false;
    e.wrap = true;
    e.pad = Some(TEXT_PAD);
    e
}

impl Shared {
    fn save_state(&self) {
        // the window state is a convenience: a failed write is not worth stopping for
        let _ = save_windows(&KernelFs, &self.home, &self.windows);
    }

    /// Call after the person closed or moved away a sticky: with none left, nothing is restored at sign-in.
    fn forget_login_item_if_none_open(&self) {
        if self.windows.open_names().is_empty() {
            // a failed write only means a later sign-in starts an app that shows nothing
            let _ = loginitems::remove(&KernelFs, &self.home, APP);
        }
    }
}

impl Sticky {
    fn load(&mut self, shared: &Shared) {
        let (text, seen) = match shared.store.load(&self.path) {
            Ok(n) => (n.text, n.fingerprint),
            Err(_) => (String::new(), Fingerprint::of(b"")),
        };
        self.editor = new_editor(&text);
        self.seen = seen;
        self.autosave.clear();
    }

    /// False when the text could not be written and must stay.
    fn flush(&mut self, shared: &Shared) -> bool {
        if !self.autosave.pending() {
            return true;
        }
        // changed by Notes meanwhile: keep both versions
        let elsewhere = shared.store.fingerprint(&self.path).is_ok_and(|now| now != self.seen);
        let ok = if elsewhere {
            shared.store.create_sticky(&self.editor.text).is_ok()
        } else {
            shared.store.save(&self.path, &self.editor.text).is_ok()
        };
        if ok {
            self.seen = Fingerprint::of(self.editor.text.as_bytes());
            self.autosave.clear();
        }
        ok
    }

    fn apply_size(&self, shared: &Shared) {
        let (w, h) = shared.windows.get(&self.name).map(|s| s.size).unwrap_or_default().pixels();
        win::resize(self.win, w, h);
    }

    fn strip(&mut self, ui: &mut Ui, shared: &mut Shared, paper: Color) {
        // "plus" at the left; "dots" and "close" at the right, on the active sticky only
        let active = ui.focused || shared.menu_of.as_deref() == Some(self.name.as_str());
        match ui.title_strip(&["plus", "dots", "close"], 1, active, shade(paper), INK) {
            StripEvent::Button(0) => shared.new_after = Some(self.name.clone()),
            StripEvent::Button(1) => shared.menu_wanted = Some(self.name.clone()),
            StripEvent::Button(_) => {
                if self.flush(shared) {
                    shared.windows.close(&self.name);
                    shared.save_state();
                    shared.forget_login_item_if_none_open();
                    ui.close();
                }
            }
            StripEvent::Drag => {
                win::begin_move(self.win);
            }
            StripEvent::None => {}
        }
    }

    fn frame(&mut self, ui: &mut Ui, shared: &mut Shared) {
        ui.intercept_close(true);
        ui.menubar("Sticky Notes", &[]);
        if ui.focused && !self.was_focused && !self.autosave.pending() && shared.store.fingerprint(&self.path).is_ok_and(|now| now != self.seen) {
            self.load(shared);
            ui.request_frame();
        }
        self.was_focused = ui.focused;

        // remember where a drag left the window
        if let Some(r) = win::rect(self.win) {
            if let Some(s) = shared.windows.get_mut(&self.name) {
                if s.pos != Some((r.x, r.y)) {
                    s.pos = Some((r.x, r.y));
                    shared.save_state();
                }
            }
        }

        let color = shared.windows.get(&self.name).map(|s| s.color).unwrap_or(0);
        let paper = papers()[color.min(5)];
        ui.edge_to_edge();
        let (w, h) = (ui.w, ui.h);
        ui.canvas().fill(0, 0, w, h, paper);
        self.strip(ui, shared, paper);
        self.editor.paper = Some((paper, INK));
        if ui.focused && !ui.has_focus() {
            ui.autofocus();
        }
        if ui.text_area(&mut self.editor, FILL) {
            self.autosave.changed(ui.now);
        }

        if self.autosave.due(ui.now) || (!ui.focused && self.autosave.pending()) {
            self.flush(shared);
        }
        // a request from the system: save and go, and be restored the next time
        if ui.close_requested() && self.flush(shared) {
            ui.close();
        }
        if self.autosave.pending() {
            ui.request_frame_in(self.autosave.wait_ms(ui.now));
        } else if !ui.focused {
            // nothing changes by itself unless the caret blinks or a save is waiting
            ui.sleep_until_input();
        }
    }
}

/// Size of the options menu: the six colors, the size, a line and two rows. 168 wide as the design draws it.
const MENU_SIZE: (i32, i32) = (168, 111);

/// The options menu of a sticky, a window of its own that closes when it loses the focus.
struct Menu {
    window: ui::Window,
}

impl Menu {
    /// Open the menu under the "..." button of the sticky in window `beside`, its top on the strip's lower edge;
    /// moved left when the screen ends. It may cover the note.
    fn open(shared: &mut Shared, name: &str, beside: i32) -> Option<Menu> {
        let r = win::rect(beside)?;
        // where `title_strip` puts the first of its two buttons at the right, inside the frame line
        let dots = r.x + r.w - theme::BORDER - 2 * (theme::ICON_TILE + theme::SP2);
        let x = dots.min(win::screen_size().0 - MENU_SIZE.0);
        let y = r.y + theme::BORDER + theme::ICON_TILE;
        let id = win::create(&win::Opts { title: "Sticky options", pos: Some((x, y)), size: MENU_SIZE, flags: win::FRAMELESS | win::NO_CHIP | win::POPUP })?;
        let window = ui::Window::new(id, true)?;
        shared.menu_of = Some(String::from(name));
        let mut menu = Menu { window };
        menu.turn(shared).then_some(menu)
    }

    fn turn(&mut self, shared: &mut Shared) -> bool {
        self.window.turn(&mut |ui| Menu::frame(ui, shared))
    }

    fn frame(ui: &mut Ui, shared: &mut Shared) {
        ui.intercept_close(true);
        ui.menubar("Sticky Notes", &[]);
        let Some(state) = shared.menu_of.as_deref().and_then(|n| shared.windows.get(n)) else { return ui.close() };
        let (color, mut size) = (state.color, state.size.index());
        ui.edge_to_edge();
        let (w, h) = (ui.w, ui.h);
        ui.canvas().fill(0, 0, w, h, theme::menu_bg());
        // The spacers put each row where the design has it, counted from the menu's top edge: the color
        // squares at 9, the size control at 31, the line at 57, the two rows at 62 and 84.
        ui.spacer(theme::SP3);
        let mut picked = None;
        ui.row(|ui| {
            ui.spacer(theme::CELL_PAD);
            picked = ui.color_row(&papers(), color, w - 2 * theme::CELL_PAD);
        });
        let mut resized = false;
        ui.spacer(theme::SP2 - theme::BORDER);
        ui.row(|ui| {
            ui.spacer(theme::CELL_PAD);
            ui.label("Size");
            // the control ends where the last color square ends
            let cells: i32 = Size::NAMES.iter().map(|n| text_width(Font::Small, n) + 2 * theme::BTN_PAD).sum();
            ui.push_right(cells + (Size::NAMES.len() as i32 + 1) * theme::BORDER + theme::CELL_PAD);
            resized = ui.segmented(&Size::NAMES, &mut size);
        });
        ui.spacer(theme::SP3);
        ui.separator();
        ui.spacer(theme::SP2);
        let to_notes = ui.menu_row("Move to Notes");
        let to_trash = ui.menu_row("Move to Trash");
        let choice = match (picked, resized, to_notes, to_trash) {
            (Some(c), ..) => Some(Choice::Color(c)),
            (_, true, ..) => Some(Choice::Size(Size::ALL[size])),
            (_, _, true, _) => Some(Choice::ToNotes),
            (_, _, _, true) => Some(Choice::ToTrash),
            _ => None,
        };
        if choice.is_some() {
            shared.choice = choice;
        }
        // a choice, Escape, a request to close or a click elsewhere ends the menu
        if choice.is_some() || !ui.focused || ui.close_requested() || ui.key_pressed().is_some_and(|k| k.code == key::ESC) {
            ui.close();
        } else {
            ui.sleep_until_input();
        }
    }
}

/// A sticky and its window.
struct Pane {
    window: ui::Window,
    sticky: Sticky,
}

impl Pane {
    /// Open a window for `name`, where and as `windows.conf` has it. `None`: no window could be made.
    fn open(shared: &mut Shared, name: &str, focus: bool) -> Option<Pane> {
        let state = shared.windows.get(name)?;
        let id = win::create(&win::Opts {
            title: "Sticky",
            pos: state.pos,
            size: state.size.pixels(),
            flags: win::FRAMELESS | win::NO_CHIP | if focus { 0 } else { win::NO_FOCUS },
        })?;
        let window = ui::Window::new(id, focus)?;
        let mut sticky = Sticky {
            win: id,
            name: String::from(name),
            path: format!("{}/{STICKY}/{name}", shared.store.root()),
            editor: new_editor(""),
            seen: Fingerprint::of(b""),
            autosave: Autosave::default(),
            was_focused: focus,
        };
        sticky.load(shared);
        let mut pane = Pane { window, sticky };
        pane.turn(shared).then_some(pane)
    }

    /// Run and show the sticky. False when it closed its window.
    fn turn(&mut self, shared: &mut Shared) -> bool {
        let sticky = &mut self.sticky;
        self.window.turn(&mut |ui| sticky.frame(ui, shared))
    }
}

/// The "+" of the sticky `from`: a new note beside it.
fn add(panes: &mut Vec<Pane>, shared: &mut Shared, from: &str) {
    let Ok(path) = shared.store.create_sticky("") else { return };
    let name = String::from(fs::file_name(&path));
    let pos = shared.windows.get(from).and_then(|s| s.pos).map(|(x, y)| (x + theme::SP6, y + theme::SP6));
    shared.windows.open(&name, MAX_OPEN);
    if let Some(s) = shared.windows.get_mut(&name) {
        s.pos = pos;
    }
    // over the limit the oldest one is hidden
    let open = shared.windows.open_names();
    let mut i = 0;
    while i < panes.len() {
        if !open.contains(&panes[i].sticky.name) && panes[i].sticky.flush(shared) {
            panes.remove(i).window.close();
        } else {
            i += 1;
        }
    }
    panes.extend(Pane::open(shared, &name, true));
    shared.save_state();
}

/// Do what was chosen in the menu to the sticky it belongs to.
fn choose(panes: &mut Vec<Pane>, shared: &mut Shared, name: &str, choice: Choice) {
    let Some(i) = panes.iter().position(|p| p.sticky.name == name) else { return };
    match choice {
        Choice::Color(c) => {
            if let Some(s) = shared.windows.get_mut(name) {
                s.color = c;
            }
        }
        Choice::Size(size) => {
            if let Some(s) = shared.windows.get_mut(name) {
                s.size = size;
            }
            panes[i].sticky.apply_size(shared);
        }
        Choice::ToNotes | Choice::ToTrash => {
            // the note leaves Sticky (or goes to the trash), and the window goes with it
            if !panes[i].sticky.flush(shared) {
                return;
            }
            let path = &panes[i].sticky.path;
            let done = if matches!(choice, Choice::ToTrash) { shared.store.trash(path).is_ok() } else { shared.store.unstick(path).is_ok() };
            if done {
                shared.windows.remove(name);
                panes.remove(i).window.close();
                shared.forget_login_item_if_none_open();
            }
        }
    }
    shared.save_state();
}

/// Draw a sticky again after something outside its window changed it. False if it closed.
fn redraw(panes: &mut Vec<Pane>, shared: &mut Shared, name: &str) {
    if let Some(i) = panes.iter().position(|p| p.sticky.name == name) {
        panes[i].window.invalidate();
        if !panes[i].turn(shared) {
            panes.remove(i).window.close();
        }
    }
}

/// Show the stickies until none is left: one wait for all windows, then each takes what is its own.
fn run(mut panes: Vec<Pane>, shared: &mut Shared) {
    let mut menu: Option<Menu> = None;
    // the sticky whose menu closed last, and when
    let mut dismissed: Option<(String, u32)> = None;
    while !panes.is_empty() {
        let windows = || panes.iter().map(|p| &p.window).chain(menu.iter().map(|m| &m.window));
        if !windows().any(|w| w.has_pending()) {
            let ids: Vec<i32> = windows().map(|w| w.id()).collect();
            let wait = windows().map(|w| w.wait_ms()).min().unwrap_or(0);
            if win::wait_any(&ids, wait) < 0 {
                break;
            }
        }
        // the menu first: a click elsewhere closes it before the window clicked acts on the same click
        if let Some(mut m) = menu.take() {
            if !m.window.poll() || (m.window.handle() && m.turn(shared)) {
                menu = Some(m);
            } else {
                m.window.close();
                if let Some(name) = shared.menu_of.take() {
                    if let Some(choice) = shared.choice.take() {
                        choose(&mut panes, shared, &name, choice);
                    }
                    redraw(&mut panes, shared, &name);
                    dismissed = Some((name, sys::now_ms()));
                }
            }
        }
        let mut i = 0;
        while i < panes.len() {
            let pane = &mut panes[i];
            if !pane.window.poll() || (pane.window.handle() && pane.turn(shared)) {
                i += 1;
            } else {
                panes.remove(i).window.close();
            }
        }
        if let Some(from) = shared.new_after.take() {
            add(&mut panes, shared, &from);
        }
        if let Some(name) = shared.menu_wanted.take() {
            let just_closed = dismissed.take().is_some_and(|(n, at)| n == name && sys::now_ms().wrapping_sub(at) < REOPEN_GUARD_MS);
            if let Some(m) = menu.take() {
                shared.menu_of = None;
                m.window.close();
            } else if !just_closed {
                if let Some(beside) = panes.iter().find(|p| p.sticky.name == name).map(|p| p.window.id()) {
                    menu = Menu::open(shared, &name, beside);
                    redraw(&mut panes, shared, &name);
                }
            }
        }
    }
    if let Some(m) = menu {
        m.window.close();
    }
    for mut pane in panes {
        pane.sticky.flush(shared);
        pane.window.close();
    }
}

pub fn main(args: Vec<String>) {
    let home = sandbox::home_dir();
    let root = format!("{}/Notes", home.trim_end_matches('/'));
    let store = match Store::open(KernelFs, &root) {
        Ok(s) => s,
        Err(e) => return sys::print(&format!("stickynotes: cannot open {root}: {e:?}\n")),
    };
    end_others();
    let mut windows = load_windows(&KernelFs, &home);
    let files: Vec<String> = store.list(Some(STICKY)).unwrap_or_default().into_iter().map(|e| e.name).collect();
    windows.keep_only(&files);

    let restore = args.get(1).is_some_and(|a| a == "--restore");
    match (args.get(1).map(String::as_str), args.get(2)) {
        (Some("--open"), Some(name)) if is_sticky_name(name) && files.contains(name) => windows.open(name, MAX_OPEN),
        (Some("--restore"), _) => {}
        _ => {
            if windows.open_names().is_empty() {
                match store.create_sticky("") {
                    Ok(path) => windows.open(fs::file_name(&path), MAX_OPEN),
                    Err(e) => return sys::print(&format!("stickynotes: cannot create a note: {e:?}\n")),
                }
            }
        }
    }
    let mut shared = Shared { store, home, windows, new_after: None, menu_wanted: None, menu_of: None, choice: None };
    shared.save_state();
    let names = shared.windows.open_names();
    let mut panes = Vec::new();
    for (i, name) in names.iter().enumerate() {
        // the newest takes the focus, except at login
        panes.extend(Pane::open(&mut shared, name, !restore && i + 1 == names.len()));
    }
    if !panes.is_empty() {
        // without the item the stickies are only missing after the next sign-in: not worth stopping for
        let _ = loginitems::add(&KernelFs, &shared.home, APP);
    }
    run(panes, &mut shared);
}
