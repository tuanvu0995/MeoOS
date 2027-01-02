//! Mouse: pointer speed and acceleration, the wheel, the buttons. The look is provisional, there is no design for
//! this page yet: it only shows settings, and what they do is in the display server (docs/ui/pointer.md).
use super::mouse_rules::{Range, DOUBLE_MS, SCROLL, SPEED};
use alloc::format;
use alloc::string::String;
use meokit::settings;
use meokit::ui::Ui;

/// The sliders of the page share their place: the track, and the column of the value at the right.
const TRACK_W: i32 = 136;
const VALUE_W: i32 = 64;

pub fn page(ui: &mut Ui) {
    // a tablet or a virtual machine's pointer gives positions: neither row would do anything
    let mouse = ui.pointer_is_relative();
    ui.section("Pointer", Ui::group_height(if mouse { 2 } else { 1 }), |ui| {
        if !mouse {
            ui.label("The pointing device in use has no speed setting.");
            return;
        }
        slider(ui, "Pointer speed", "mouse.speed", 100, SPEED, |v| format!("{v}%"));
        switch(ui, "Pointer acceleration", "mouse.acceleration", true);
    });
    ui.section("Scrolling", Ui::group_height(2), |ui| {
        slider(ui, "Scroll speed", "mouse.scroll_speed", 100, SCROLL, |v| format!("{v}%"));
        switch(ui, "Natural scrolling", "mouse.natural_scroll", false);
    });
    ui.section("Buttons", Ui::group_height(2), |ui| {
        let mut right = settings::get_bool("mouse.swap_buttons", false) as usize;
        if ui.segmented_row("Primary button", &["Left", "Right"], &mut right) {
            settings::set_bool("mouse.swap_buttons", right == 1);
        }
        slider(ui, "Double-click time", "mouse.double_click_ms", 450, DOUBLE_MS, |v| format!("{v} ms"));
    });
}

fn slider(ui: &mut Ui, label: &str, key: &str, default: i32, range: Range, text: impl Fn(i32) -> String) {
    let stored = settings::get_int(key, default);
    let at = range.place(stored);
    let mut place = at;
    // the stored value may lie between two places of the slider: it is shown as it is
    let value = |p: i32| if p == at { stored } else { range.value(p) };
    if ui.slider_row(label, &mut place, TRACK_W, VALUE_W, |p| text(value(p))) && place != at {
        settings::set_int(key, range.value(place));
    }
}

fn switch(ui: &mut Ui, label: &str, key: &str, default: bool) {
    let mut on = settings::get_bool(key, default);
    if ui.toggle(label, &mut on) {
        settings::set_bool(key, on);
    }
}
