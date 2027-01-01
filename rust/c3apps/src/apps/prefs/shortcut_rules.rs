//! The system's shortcuts as the Keyboard page shows and changes them: which keys each action has, what the
//! setting `keyboard.shortcuts` holds and which keys a new shortcut may use. The display server applies the
//! setting (gui/hotkeys.c); the two tables of actions are compared by tools/test_shortcut_rules.rs.
use alloc::format;
use alloc::string::String;

/// Modifiers held beside Leader, and Leader itself, as in the mods of a key event.
pub const SHIFT: u8 = 1;
pub const CTRL: u8 = 2;
pub const ALT: u8 = 4;
pub const LEADER: u8 = 8;

/// An action the user can give other keys: its name in the setting, and the keys it has by itself (the
/// modifiers beside Leader, and the evdev code).
pub struct Action {
    pub name: &'static str,
    pub mods: u8,
    pub code: u8,
}

const fn a(name: &'static str, mods: u8, code: u8) -> Action {
    Action { name, mods, code }
}

/// In the order of gui/hotkeys.c.
pub const ACTIONS: [Action; 16] = [
    a("search", 0, 57),
    a("clipboard", SHIFT, 47),
    a("lock", 0, 38),
    a("close", 0, 17),
    a("minimize", 0, 50),
    a("half_left", CTRL, 105),
    a("half_right", CTRL, 106),
    a("maximize", CTRL, 103),
    a("restore", CTRL, 108),
    a("desktop", SHIFT, 32),
    a("terminal", 0, 28),
    a("quit", 0, 16),
    a("new_window", 0, 49),
    a("shot_screen", SHIFT, 4),
    a("shot_area", SHIFT, 5),
    a("shot_bar", SHIFT, 6),
];

/// A row of the list.
pub enum Row {
    /// An action of `ACTIONS`, by its name there, and what the list calls it.
    Edit(&'static str, &'static str),
    /// A shortcut that cannot be changed: label, keys, and whether they start with the Leader key.
    Fixed(&'static str, &'static str, bool),
}

pub const GROUPS: [&str; 4] = ["General", "Windows", "Apps", "Screenshots"];

pub fn rows(group: usize) -> &'static [Row] {
    use Row::{Edit, Fixed};
    match group {
        0 => &[
            Fixed("Open Start menu", "", true),
            Edit("search", "Search"),
            Edit("clipboard", "Clipboard history"),
            Edit("lock", "Lock screen"),
            Fixed("Open the menus", "F10", false),
            Fixed("Log out", "Ctrl+Alt+Backspace", false),
        ],
        1 => &[
            Edit("close", "Close window"),
            Edit("minimize", "Minimise"),
            Fixed("Switch window", "+Tab", true),
            Edit("half_left", "Left half"),
            Edit("half_right", "Right half"),
            Edit("maximize", "Maximise"),
            Edit("restore", "Restore"),
            Edit("desktop", "Show desktop"),
            Fixed("Move window", "+drag", true),
            Fixed("Resize window", "+right drag", true),
        ],
        2 => &[Edit("terminal", "Open Terminal"), Edit("quit", "Quit app"), Edit("new_window", "New window"), Fixed("Switch to app", "+1 to 9", true)],
        _ => &[Edit("shot_screen", "Whole screen"), Edit("shot_area", "Area"), Edit("shot_bar", "Capture bar")],
    }
}

pub fn index(name: &str) -> usize {
    ACTIONS.iter().position(|a| a.name == name).unwrap_or(0)
}

/// The keys every action has now: (modifiers beside Leader, code), code 0 for none.
#[derive(Clone, Copy, PartialEq, Debug)]
pub struct Keys(pub [(u8, u8); ACTIONS.len()]);

impl Keys {
    /// From the setting's text, "name=mods:code;..."; what is not understood keeps its own keys.
    pub fn parse(text: &str) -> Keys {
        let mut k = Keys(core::array::from_fn(|i| (ACTIONS[i].mods, ACTIONS[i].code)));
        for entry in text.split(';') {
            let Some((name, keys)) = entry.split_once('=') else { continue };
            let Some((mods, code)) = keys.split_once(':') else { continue };
            let (Ok(mods), Ok(code)) = (mods.parse::<u8>(), code.parse::<u8>()) else { continue };
            if let Some(i) = ACTIONS.iter().position(|a| a.name == name) {
                if mods <= SHIFT | CTRL | ALT {
                    k.0[i] = (mods, code);
                }
            }
        }
        k
    }

    /// The setting's text: only what differs from the actions' own keys.
    pub fn text(&self) -> String {
        let mut out = String::new();
        for (a, &(mods, code)) in ACTIONS.iter().zip(&self.0) {
            if (mods, code) != (a.mods, a.code) {
                if !out.is_empty() {
                    out.push(';');
                }
                out.push_str(&format!("{}={}:{}", a.name, mods, code));
            }
        }
        out
    }

    /// Give action `i` these keys; an action that had them has none afterwards.
    pub fn set(&mut self, i: usize, mods: u8, code: u8) {
        if code != 0 {
            for other in self.0.iter_mut() {
                if *other == (mods, code) {
                    *other = (0, 0);
                }
            }
        }
        self.0[i] = (mods, if code == 0 { 0 } else { code });
    }
}

/// What a key pressed while a shortcut is asked for means.
#[derive(PartialEq, Debug)]
pub enum Pressed {
    /// Esc: leave the shortcut as it is.
    Cancel,
    /// Backspace or Delete: the action gets no shortcut.
    Clear,
    Set(u8, u8),
    /// Not a shortcut the system can use, and why.
    Refused(&'static str),
}

/// `mods` as held (with `LEADER`), `code` the evdev code.
pub fn pressed(mods: u8, code: u32) -> Pressed {
    let held = mods & (SHIFT | CTRL | ALT);
    let leader = mods & LEADER != 0;
    if mods & (LEADER | SHIFT | CTRL | ALT) == 0 {
        match code {
            1 => return Pressed::Cancel,
            14 | 111 => return Pressed::Clear,
            _ => {}
        }
    }
    if !leader {
        return Pressed::Refused("Hold the Leader key too");
    }
    let code = if code == 96 { 28 } else { code };
    let Ok(code) = u8::try_from(code) else { return Pressed::Refused("That key cannot be used") };
    if name(code).is_empty() {
        return Pressed::Refused("That key cannot be used");
    }
    // the switcher, the dock's places and closing a window beside its tabs are fixed
    if code == 15 || held == 0 && (2..=10).contains(&code) || held == SHIFT && code == 17 {
        return Pressed::Refused("Used by the system");
    }
    // Leader with A, Z, X, C or V is what every app edits with
    if held == 0 && matches!(code, 30 | 44 | 45 | 46 | 47) {
        return Pressed::Refused("Used for editing");
    }
    Pressed::Set(held, code)
}

/// The name of a key, empty for one that has no place in a shortcut.
pub fn name(code: u8) -> &'static str {
    const DIGITS: &str = "1234567890-=";
    const ROWS: [(u8, &str); 4] = [(2, DIGITS), (16, "QWERTYUIOP[]"), (30, "ASDFGHJKL;'`"), (43, "\\ZXCVBNM,./")];
    for (first, keys) in ROWS {
        let at = code.wrapping_sub(first) as usize;
        if code >= first && at < keys.len() {
            return &keys[at..at + 1];
        }
    }
    match code {
        1 => "Esc",
        14 => "Backspace",
        15 => "Tab",
        28 => "Enter",
        57 => "Space",
        59..=68 => ["F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10"][(code - 59) as usize],
        87 => "F11",
        88 => "F12",
        102 => "Home",
        103 => "Up",
        104 => "PgUp",
        105 => "Left",
        106 => "Right",
        107 => "End",
        108 => "Down",
        109 => "PgDn",
        110 => "Ins",
        111 => "Del",
        _ => "",
    }
}

/// The keys as the list shows them after the Leader key's icon; "None" for no shortcut.
pub fn label(mods: u8, code: u8) -> String {
    if code == 0 {
        return String::from("None");
    }
    let m = |bit: u8, text: &'static str| if mods & bit != 0 { text } else { "" };
    format!("+{}{}{}{}", m(CTRL, "Ctrl+"), m(ALT, "Alt+"), m(SHIFT, "Shift+"), name(code))
}
