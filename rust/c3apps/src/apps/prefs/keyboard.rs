//! Keyboard: which key is the Leader key, and the system's shortcuts (docs/text-input.md, "Global shortcuts").
use meokit::gfx::{font_height, Font};
use meokit::settings;
use meokit::ui::{theme, Ui};

const KEY_LEADER_ALT: &str = "keyboard.leader_alt";
/// Where the second column of the table starts, from the panel's inner left edge.
const KEYS_X: i32 = 340;
/// The space inside the table before the first column.
const CELL_X: i32 = 8;
/// From the last row of the table to the line that closes the panel.
const BOTTOM: i32 = 8;
/// The paw is a 12 px icon; this much lies between it and the keys after it.
const PAW: i32 = 12;
const PAW_GAP: i32 = 2;

/// What the Leader key does: the action, and what is pressed with it (empty: Leader alone). Keep it equal to
/// the table of the display server (gui/hotkeys.c); only what is built is listed.
const SHORTCUTS: [(&str, &str); 14] = [
    ("Open Start menu", ""),
    ("Lock screen", "+L"),
    ("Open Terminal", "+Enter"),
    ("Close window", "+W"),
    ("Quit app", "+Q"),
    ("Switch to app", "+1 to 9"),
    ("Switch window", "+Tab"),
    ("Left half", "+Ctrl+Left"),
    ("Right half", "+Ctrl+Right"),
    ("Maximise", "+Ctrl+Up"),
    ("Restore", "+Ctrl+Down"),
    ("Show desktop", "+Shift+D"),
    ("Move window", "+drag"),
    ("Resize window", "+right drag"),
];

pub fn page(ui: &mut Ui) {
    // the rows of the table have the height of its head, and a line lies between the head and them
    let table = theme::HEAD_H * (1 + SHORTCUTS.len() as i32) + theme::BORDER;
    // as `Ui::group_height`, with the space under the last row that this panel has
    let above = font_height(Font::Small) - font_height(Font::Small) / 2 + theme::PANEL_PAD_TOP;
    let height = above + theme::ROW_H + table + BOTTOM + 2 * theme::BORDER;
    ui.section("Shortcuts", height, |ui| {
        let mut alt = settings::get_bool(KEY_LEADER_ALT, false) as usize;
        if ui.segmented_row("Leader key", &["Cmd / Win", "Alt"], &mut alt) {
            settings::set_bool(KEY_LEADER_ALT, alt == 1);
        }
        head(ui);
        for (action, keys) in SHORTCUTS {
            line(ui, action, keys);
        }
    });
}

/// The head of the table, in the dim color with a line under it.
fn head(ui: &mut Ui) {
    let w = ui.width_available();
    let r = ui.place(w, theme::HEAD_H + theme::BORDER);
    let y = r.y + (theme::HEAD_H - font_height(Font::Body)) / 2;
    let s = ui.canvas();
    s.text(Font::Body, r.x + CELL_X, y, "Action", theme::text2());
    s.text(Font::Body, r.x - theme::PANEL_PAD_X + KEYS_X, y, "Keys", theme::text2());
    s.fill(r.x, r.y + theme::HEAD_H, r.w, theme::BORDER, theme::line());
}

/// An action, and in the second column the paw of the Leader key with the keys pressed with it.
fn line(ui: &mut Ui, action: &str, keys: &str) {
    let w = ui.width_available();
    let r = ui.place(w, theme::HEAD_H);
    let y = r.y + (r.h - font_height(Font::Body)) / 2;
    let x = r.x - theme::PANEL_PAD_X + KEYS_X;
    let s = ui.canvas();
    s.text(Font::Body, r.x + CELL_X, y, action, theme::fg());
    s.icon12("leader", x, r.y + (r.h - PAW) / 2, theme::fg());
    s.text(Font::Body, x + PAW + PAW_GAP, y, keys, theme::fg());
}
