//! Appearance: light or dark, the accent color, and the wallpaper (docs/ui/desktop.md).
use crate::desktop::pictures::{Painter, PICTURES};
use crate::desktop::wallpaper::Position;
use crate::desktop::grid::IconSize;
use crate::files_rules;
use crate::desktop::set_wallpaper;
use crate::desktop::{ Choice, NONE, OWN};
use alloc::format;
use alloc::string::String;
use meokit::chooser::{self, Answer, Chooser, Filter};
use meokit::gfx::{font_height, text_width, Font};
use meokit::settings;
use meokit::ui::{theme, Ui};

/// A picture's small copy in the panel; smaller in a narrow window, with the same shape.
const THUMB_W: i32 = 80;
const THUMB_GAP: i32 = 6;
/// Space above and below the row of pictures.
const THUMB_PAD: i32 = 4;
/// Between the name of the picture and "Choose...": closer than other rows of this kind, as drawn.
const VALUE_GAP: i32 = meokit::ui::theme::SP2;
/// The desktop's own settings that the panel also offers (docs/system/settings.md).
const KEY_SHOW_ICONS: &str = "desktop.show_icons";
const KEY_ICON_SIZE: &str = "desktop.icon_size";

/// The values of `ui.accent` in the order the design shows their colors: pink, teal, yellow, green, blue, red.
const ACCENTS: [i32; 6] = [0, 2, 4, 3, 1, 5];

/// What the page keeps between frames.
#[derive(Default)]
pub struct State {
    /// The file chooser behind "Choose...", while it is open.
    choosing: Option<Chooser>,
    /// Why the chosen file could not become the wallpaper, until the user has read it.
    failed: Option<String>,
}

impl State {
    /// Close the chooser: the page it answers to is no longer shown.
    pub fn leave(&mut self) {
        *self = State::default();
    }
}

pub fn page(ui: &mut Ui, st: &mut State) {
    ui.section("Theme", Ui::group_height(2), |ui| {
        let mut dark = settings::get_bool("ui.dark", false) as usize;
        if ui.segmented_row("Mode", &["Light", "Dark"], &mut dark) {
            settings::set_bool("ui.dark", dark == 1);
        }
        let colors = [theme::pink(), theme::teal(), theme::yellow(), theme::green(), theme::blue(), theme::red()];
        let current = settings::get_int("ui.accent", 0);
        // an accent the page does not offer (graphite) shows no swatch as chosen
        let mut chosen = ACCENTS.iter().position(|a| *a == current).unwrap_or(ACCENTS.len());
        if ui.swatches_row("Accent colour", &colors, &mut chosen) {
            if let Some(a) = ACCENTS.get(chosen) {
                settings::set_int("ui.accent", *a);
            }
        }
    });
    desktop_group(ui, st);
    dock_group(ui);
    // a dialog comes last in a frame
    if let Some(message) = &st.failed {
        if ui.dialog("Cannot use this picture", message, &["OK"]).is_some() {
            st.failed = None;
            ui.request_frame();
        }
    }
}

/// Where the dock is, how large it is and when it gets out of the way (docs/ui/dock.md).
fn dock_group(ui: &mut Ui) {
    ui.section("Dock", Ui::group_height(3), |ui| {
        setting_row(ui, "Edge", &["Left", "Bottom", "Right"], "dock.edge", 1);
        setting_row(ui, "Icon size", &["Small", "Normal"], "dock.size", 1);
        setting_row(ui, "Hide", &["Never", "Maximised", "Always"], "dock.hide", 1);
    });
}

/// A choice that is a number in the settings: the place of the chosen word.
fn setting_row(ui: &mut Ui, label: &str, words: &[&str], key: &str, default: i32) {
    let mut at = settings::get_int(key, default).clamp(0, words.len() as i32 - 1) as usize;
    if ui.segmented_row(label, words, &mut at) {
        settings::set_int(key, at as i32);
    }
}

/// The wallpaper and the icons, as the design draws the panel.
fn desktop_group(ui: &mut Ui, st: &mut State) {
    // taken before the settings are read, so that a new picture is not overwritten with the old choice
    poll_chooser(ui, st);
    let mut choice = Choice::read();
    let before = choice;
    let height = Ui::group_height(4) + THUMB_W * 5 / 8 + 2 * THUMB_PAD;
    ui.section("Desktop", height, |ui| {
        picture_row(ui, &mut choice);
        let name = match PICTURES.get(choice.picture as usize) {
            Some(p) => p.name,
            None if choice.picture == OWN => "Your picture",
            None => "None",
        };
        picture_name_row(ui, st, name);
        let mut at = choice.position as usize;
        if ui.segmented_row("Position", &["Fill", "Fit", "Centre"], &mut at) {
            choice.position = [Position::Fill, Position::Fit, Position::Centre][at.min(2)];
        }
        let mut show = settings::get_bool(KEY_SHOW_ICONS, true);
        if ui.toggle("Show icons", &mut show) {
            settings::set_bool(KEY_SHOW_ICONS, show);
        }
        let mut size = IconSize::from_setting(settings::get_int(KEY_ICON_SIZE, 0)) as usize;
        if ui.segmented_row("Icon size", &["Small", "Normal", "Large"], &mut size) {
            settings::set_int(KEY_ICON_SIZE, size as i32);
        }
    });
    if choice != before {
        choice.save();
    }
}

/// "Picture", the chosen one and the button that takes a file of the user's.
fn picture_name_row(ui: &mut Ui, st: &mut State, name: &str) {
    if ui.value_button_row_gap("Picture", name, "Choose...", st.choosing.is_none(), VALUE_GAP) {
        // "" leaves the choice of the first folder to the chooser
        match chooser::choose_open(ui, Filter::Pictures, "") {
            Ok(c) => st.choosing = Some(c),
            Err(_) => st.failed = Some(String::from("The file chooser cannot be shown.")),
        }
        ui.request_frame();
    }
}

/// Take the file the chooser answers with as the wallpaper. Its path and name are untrusted.
fn poll_chooser(ui: &mut Ui, st: &mut State) {
    let Some(answer) = st.choosing.as_mut().and_then(|c| c.poll(ui)) else { return };
    st.choosing = None;
    if let Answer::Chosen(file) = answer {
        if let Err(e) = set_wallpaper(file.path()) {
            st.failed = Some(format!("{}: {}.", files_rules::drawn(file.name()), e.reason()));
        }
    }
    ui.request_frame();
}

/// "None" and the built-in pictures.
fn picture_row(ui: &mut Ui, choice: &mut Choice) {
    let dark = settings::get_bool("ui.dark", false);
    let count = PICTURES.len() + 1;
    let gaps = (count as i32 - 1) * THUMB_GAP;
    let w = THUMB_W.min((ui.width_available() - gaps) / count as i32).max(16);
    // the user's own picture is none of these
    let mut chosen = match choice.picture {
        NONE => 0,
        p if p < NONE => p as usize + 1,
        _ => count,
    };
    let changed = ui.picture_tiles(count, (w, w * 5 / 8), (THUMB_GAP, THUMB_PAD), &mut chosen, |s, i, r| {
        match i.checked_sub(1).and_then(|p| PICTURES.get(p)) {
            Some(picture) => {
                let painter = Painter::new(picture, dark, Position::Fill, (r.w, r.h), 0);
                s.paint(r.x, r.y, r.w, r.h, (i * 2 + usize::from(dark)) as u32, |y, x, row| painter.row(y, x, row));
            }
            None => {
                s.fill(r.x, r.y, r.w, r.h, theme::desktop());
                let x = r.x + (r.w - text_width(Font::Small, "None")) / 2;
                s.text(Font::Small, x, r.y + (r.h - font_height(Font::Small)) / 2, "None", theme::text2());
            }
        }
    });
    if changed {
        choice.picture = if chosen == 0 { NONE } else { chosen as i32 - 1 };
    }
}
