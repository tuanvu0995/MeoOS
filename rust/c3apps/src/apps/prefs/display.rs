//! Display: the interface size, with a sample of each choice at the size it really has, and what is known of the
//! screen (docs/system/settings.md, "Display"). The monitor's name and refresh rate cannot be read by a program yet, so
//! they have no row.

use super::display_rules::{chosen, logical, offered};
use alloc::format;
use alloc::vec::Vec;
use meokit::gfx::{font_height, text_width, Font};
use meokit::ui::{theme, Ui};
use meokit::{appicon, settings};

const KEY: &str = "ui.scale";

const BOX_W: i32 = 110;
const BOX_H: i32 = 56;
const ICON: i32 = 16;
const ICON_GAP: i32 = 6;
const WORD: &str = "Aa";

extern "C" {
    fn win_screen_size(w: *mut i32, h: *mut i32);
}

/// The screen in real pixels. `percent`: the size the window is drawn at.
fn real_screen(percent: i32) -> (i32, i32) {
    let (mut w, mut h) = (0, 0);
    unsafe { win_screen_size(&mut w, &mut h) };
    // the system's size is logical and rounded down: rounding up finds the real one again
    ((w * percent + 99) / 100, (h * percent + 99) / 100)
}

pub fn page(ui: &mut Ui) {
    let percent = ui.canvas().percent();
    let real = real_screen(percent);
    let sizes: Vec<(i32, &str)> = offered(real).collect();
    let now = chosen(settings::get_int(KEY, 100), real);
    let names: Vec<&str> = sizes.iter().map(|s| s.1).collect();
    let tiles_h = BOX_H + theme::SP1 / 2 + font_height(Font::Small);
    ui.section("Size", Ui::group_height(1) + tiles_h + theme::ROW_GAP, |ui| {
        let mut at = sizes.iter().position(|s| s.0 == now).unwrap_or(0);
        let changed = ui.option_tiles(&names, (BOX_W, BOX_H), &mut at, |s, i, cell, fill| {
            let size = sizes[i].0;
            // the sample in logical pixels of its own size, and centred by the real pixels it takes
            let (w, h) = (ICON + ICON_GAP + text_width(Font::Body, WORD), ICON);
            let in_window = |v: i32| (v * size + 50) / 100 * 100 / percent;
            let (x, y) = (cell.x + (cell.w - in_window(w)) / 2, cell.y + (cell.h - in_window(h)) / 2);
            s.sample(x, y, w, h, size, fill, |s| {
                s.fill(0, 0, w, h, fill);
                appicon::draw(s, 0, 0, ICON, appicon::builtin("explorer"), "explorer", "Files");
                s.text(Font::Body, ICON + ICON_GAP, (h - font_height(Font::Body)) / 2, WORD, theme::fg());
            });
        });
        if changed {
            settings::set_int(KEY, sizes[at].0);
        }
        let (w, h) = logical(real, now);
        ui.value_row("Looks like", &format!("{w} x {h}"));
    });
    ui.section("Screen", Ui::group_height(1), |ui| {
        ui.value_row("Resolution", &format!("{} x {}", real.0, real.1));
    });
}
