//! Keyboard: key repeat and the modifier keys (Typing), and the system's shortcuts, which can be given other
//! keys (Shortcuts). The display server applies what is set here (docs/ui/text-input.md, "Global shortcuts").
use super::mouse_rules::Range;
use super::shortcut_rules::{self as rules, Keys, Pressed, Row};
use alloc::format;
use alloc::string::String;
use meokit::settings;
use meokit::ui::{key, segmented_width, theme, Ui};
use meokit::ui_extra::{ButtonKind, KeyCell};

const KEY_LEADER_ALT: &str = "keyboard.leader_alt";
const KEY_REPEAT: &str = "keyboard.repeat";
const KEY_DELAY: &str = "keyboard.repeat_delay_ms";
const KEY_RATE: &str = "keyboard.repeat_rate";
const KEY_CAPS: &str = "keyboard.caps_lock";
const KEY_SHORTCUTS: &str = "keyboard.shortcuts";
const KEY_FN: &str = "keyboard.fn_keys";

const RATE: Range = Range(2, 30, 50);
const DELAY: Range = Range(200, 400, 2000);
const TRACK_W: i32 = 136;
const VALUE_W: i32 = 64;
/// The list of categories, and the rows of the longest one.
const GROUPS_W: i32 = 112;
const ROWS: i32 = 10;

#[derive(Default)]
pub struct State {
    tab: usize,
    group: usize,
    /// The action waiting for its new keys.
    asking: Option<usize>,
    /// Why the last key pressed was not taken.
    refused: &'static str,
    /// What is typed to try the repeat.
    test: String,
}

impl State {
    /// Another page was opened: nothing waits for keys any more.
    pub fn leave(&mut self) {
        self.asking = None;
        self.refused = "";
    }
}

pub fn page(ui: &mut Ui, st: &mut State) {
    const TABS: [&str; 2] = ["Typing", "Shortcuts"];
    ui.row(|ui| {
        let room = (ui.width_available() - segmented_width(&TABS)) / 2;
        ui.spacer(room.max(0));
        if ui.segmented(&TABS, &mut st.tab) {
            st.leave();
        }
    });
    if st.tab == 0 {
        typing(ui, st);
    } else {
        shortcuts(ui, st);
    }
}

fn typing(ui: &mut Ui, st: &mut State) {
    ui.section("Key repeat", Ui::group_height(4), |ui| {
        let mut on = settings::get_bool(KEY_REPEAT, true);
        if ui.toggle("Repeat held keys", &mut on) {
            settings::set_bool(KEY_REPEAT, on);
        }
        slider(ui, "Repeat rate", KEY_RATE, RATE, |v| format!("{v} /s"));
        slider(ui, "Delay until repeat", KEY_DELAY, DELAY, |v| format!("{v} ms"));
        ui.label_row("Test", |ui| {
            ui.text_input(&mut st.test);
        });
    });
    let apple = ui.has_apple_keyboard();
    ui.section("Modifier keys", Ui::group_height(if apple { 3 } else { 2 }), |ui| {
        let mut caps = settings::get_int(KEY_CAPS, 0).clamp(0, 3) as usize;
        if ui.segmented_row("Caps Lock key", &["Caps Lock", "Ctrl", "Esc", "Off"], &mut caps) {
            settings::set_int(KEY_CAPS, caps as i32);
        }
        let mut alt = settings::get_bool(KEY_LEADER_ALT, false) as usize;
        if ui.segmented_row("Leader key", &["Cmd / Win", "Alt"], &mut alt) {
            settings::set_bool(KEY_LEADER_ALT, alt == 1);
        }
        if apple {
            let mut plain = settings::get_bool(KEY_FN, false);
            if ui.toggle("F1-F12 as standard function keys", &mut plain) {
                settings::set_bool(KEY_FN, plain);
            }
        }
    });
    if ui.footer_row("", &[("Reset", ButtonKind::Normal, true)]) == Some(0) {
        settings::set_bool(KEY_REPEAT, true);
        settings::set_int(KEY_RATE, RATE.1);
        settings::set_int(KEY_DELAY, DELAY.1);
        settings::set_int(KEY_CAPS, 0);
        settings::set_bool(KEY_LEADER_ALT, false);
        settings::set_bool(KEY_FN, false);
    }
}

fn slider(ui: &mut Ui, label: &str, key: &str, range: Range, text: impl Fn(i32) -> String) {
    let stored = settings::get_int(key, range.1);
    let at = range.place(stored);
    let mut place = at;
    // the stored value may lie between two places of the slider: it is shown as it is
    let value = |p: i32| if p == at { stored } else { range.value(p) };
    if ui.slider_row(label, &mut place, TRACK_W, VALUE_W, |p| text(value(p))) && place != at {
        settings::set_int(key, range.value(place));
    }
}

fn shortcuts(ui: &mut Ui, st: &mut State) {
    let stored = settings::get_string(KEY_SHORTCUTS).unwrap_or_default();
    let mut keys = Keys::parse(&stored);
    if let Some(i) = st.asking {
        ui.capture_shortcut();
        if let Some(k) = ui.key_pressed().filter(|k| k.code >= key::CODE) {
            st.refused = "";
            match rules::pressed(k.mods, k.code - key::CODE) {
                Pressed::Cancel => st.asking = None,
                Pressed::Clear => {
                    keys.set(i, 0, 0);
                    st.asking = None;
                }
                Pressed::Set(mods, code) => {
                    keys.set(i, mods, code);
                    st.asking = None;
                }
                Pressed::Refused(why) => st.refused = why,
            }
        }
    }
    let height = Ui::group_height(0) + ROWS * theme::HEAD_H;
    // the columns are two closures: what they change is kept aside and taken over after them
    let (group, asking) = (st.group, st.asking);
    let (mut chosen, mut asked) = (None, None);
    ui.section("Shortcuts", height, |ui| {
        ui.columns(
            GROUPS_W,
            |ui| {
                for (g, name) in rules::GROUPS.iter().enumerate() {
                    if ui.category_row(name, group == g) {
                        chosen = Some(g);
                    }
                }
            },
            |ui| {
                ui.row_gap(0);
                for row in rules::rows(group) {
                    match *row {
                        Row::Fixed(label, text, paw) => {
                            ui.shortcut_row(label, paw, text, KeyCell::Fixed);
                        }
                        Row::Edit(name, label) => {
                            let i = rules::index(name);
                            let (mods, code) = keys.0[i];
                            let cell = if asking == Some(i) { KeyCell::Waiting } else { KeyCell::Change };
                            if ui.shortcut_row(label, true, &rules::label(mods, code), cell) {
                                asked = Some(i);
                            }
                        }
                    }
                }
            },
        );
    });
    if let Some(g) = chosen {
        st.group = g;
        st.leave();
    }
    if asked.is_some() {
        st.asking = asked;
        st.refused = "";
    }
    if ui.footer_row(st.refused, &[("Restore defaults", ButtonKind::Normal, true)]) == Some(0) {
        keys = Keys::parse("");
        st.leave();
    }
    let text = keys.text();
    if text != stored {
        settings::set_string(KEY_SHORTCUTS, &text);
    }
}
