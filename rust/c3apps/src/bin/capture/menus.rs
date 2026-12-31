//! The app's menus, declared on the window that has the choices (`win_set_menus`, include/win.h). The display
//! server draws menus under a title bar, so these windows, which have none, show nothing of them today; a
//! choice still arrives as `EV_MENU`.

use super::controls::Action;
use super::{Choices, Mode};
use alloc::string::String;
use capture_core::name::SaveTo;
use meokit::win;

/// The item lines in the order they are declared, menu by menu. The number of a line, separators counted, is
/// what `EV_MENU` sends back.
const MENUS: [(&str, &[Option<(&str, Action)>]); 2] = [
    (
        "Capture",
        &[
            Some(("Screen", Action::Mode(Mode::Screen))),
            Some(("Window", Action::Mode(Mode::Window))),
            Some(("Area", Action::Mode(Mode::Area))),
            None,
            Some(("Close", Action::Close)),
        ],
    ),
    (
        "Options",
        &[
            Some(("Save to Screenshots", Action::Save(SaveTo::Screenshots))),
            Some(("Save to Desktop", Action::Save(SaveTo::Desktop))),
            None,
            Some(("No timer", Action::Timer(0))),
            Some(("3 s timer", Action::Timer(3))),
            Some(("10 s timer", Action::Timer(10))),
        ],
    ),
];

/// Declare the menus of window `id`, the current choices checked.
pub fn declare(id: i32, choices: &Choices) {
    let mut spec = String::from("@Capture\n");
    for (title, items) in MENUS {
        spec.push_str(title);
        spec.push('\n');
        for item in items {
            spec.push('\t');
            let Some((label, action)) = item else {
                spec.push_str("-\n");
                continue;
            };
            spec.push_str(label);
            let checked = match action {
                Action::Mode(m) => Some(*m == choices.mode),
                Action::Save(s) => Some(*s == choices.save),
                Action::Timer(t) => Some(*t == choices.timer),
                _ => None,          // picture or video is chosen on the bar only
            };
            if let Some(on) = checked {
                spec.push_str(if on { "\t\tc" } else { "\t\tu" });
            }
            spec.push('\n');
        }
    }
    win::set_menus(id, &spec);
}

/// What the item line `number` stands for.
pub fn action(number: u32) -> Option<Action> {
    MENUS.iter().flat_map(|(_, items)| items.iter()).nth(number as usize)?.map(|(_, action)| action)
}
