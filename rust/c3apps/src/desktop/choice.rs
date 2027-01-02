//! The user's wallpaper, as the desktop draws it and System Settings shows it: the settings behind it
//! and `set_wallpaper`, the call for apps that want a picture file of the user as the wallpaper
//! (docs/ui/desktop.md).

use super::own::{self, Error, Own};
use super::pictures::{Painter, Picture, PICTURES};
use super::wallpaper::Position;
use meokit::settings;
use meokit::ui::theme;

const KEY_PICTURE: &str = "desktop.wallpaper";
const KEY_POSITION: &str = "desktop.wallpaper_position";
/// Goes up every time another picture of the user's own is taken.
const KEY_OWN: &str = "desktop.wallpaper_own";

/// Values of the picture setting after the built-in pictures: a flat colour, and the user's own file.
pub const NONE: i32 = PICTURES.len() as i32;
pub const OWN: i32 = NONE + 1;
#[derive(Clone, Copy, PartialEq)]
pub struct Choice {
    pub picture: i32,
    pub position: Position,
    /// Which picture of the user's own is kept (`KEY_OWN`).
    own: i32,
}

const POSITIONS: [Position; 3] = [Position::Fill, Position::Fit, Position::Centre];

impl Choice {
    pub fn read() -> Choice {
        let position = settings::get_int(KEY_POSITION, 0).clamp(0, 2) as usize;
        Choice {
            picture: settings::get_int(KEY_PICTURE, 0).clamp(0, OWN),
            position: POSITIONS[position],
            own: settings::get_int(KEY_OWN, 0),
        }
    }

    pub fn save(&self) {
        settings::set_int(KEY_PICTURE, self.picture);
        let position = POSITIONS.iter().position(|p| *p == self.position).unwrap_or(0);
        settings::set_int(KEY_POSITION, position as i32);
    }

    /// The built-in picture chosen, if it is one.
    pub fn built_in(&self) -> Option<&'static Picture> {
        PICTURES.get(self.picture as usize)
    }

    /// What to draw behind the icons of a screen of this size, in the current theme. `None`: only the colour.
    /// The first built-in picture stands in for a picture of the user's own that cannot be shown (`Own::load`).
    /// Decoding that picture takes a moment.
    pub fn backdrop(&self, screen: (i32, i32)) -> Option<Backdrop> {
        // the theme's desktop colour shows beside a picture
        let background = theme::desktop() & 0x00FF_FFFF;
        let built_in = |p: &Picture| {
            Backdrop::BuiltIn(Painter::new(p, settings::get_bool("ui.dark", false), self.position, screen, background))
        };
        match self.built_in() {
            Some(p) => Some(built_in(p)),
            None if self.picture == OWN => Some(
                Own::load(screen, self.position, background).map_or_else(|| built_in(&PICTURES[0]), Backdrop::Own),
            ),
            None => None,
        }
    }
}

/// A wallpaper ready to give any part of any row of the screen.
pub enum Backdrop {
    BuiltIn(Painter),
    Own(Own),
}

impl Backdrop {
    /// Put row `y` of the screen from column `x0` on into `out`; `colour` shows where the picture does not.
    pub fn row(&self, y: i32, x0: i32, out: &mut [u32], colour: u32) {
        match self {
            Backdrop::BuiltIn(p) => p.row(y, x0, out),
            Backdrop::Own(o) => {
                out.fill(colour);
                o.row(y, x0, out);
            }
        }
    }
}

/// Take a copy of the picture file at `path` as the signed-in user's wallpaper.
pub fn set_wallpaper(path: &str) -> Result<(), Error> {
    own::keep(path)?;
    // the number tells the desktop that the copy is another one
    let next = settings::get_int(KEY_OWN, 0).wrapping_add(1) & 0x7FFF_FFFF;
    if !settings::set_int(KEY_OWN, next) || !settings::set_int(KEY_PICTURE, OWN) {
        return Err(Error::Settings);
    }
    Ok(())
}
