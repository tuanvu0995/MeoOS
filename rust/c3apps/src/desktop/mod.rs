//! The parts of the desktop that need no screen: shortcut files, where the icons stand, the built-in wallpapers
//! and scaling a picture to the size of the screen. No drawing and no file access here, so all of it is tested on the host
//! (`tools/test-desktop.sh`). File formats and rules are described in docs/ui/desktop.md; change both together.
//! The exceptions are `choice.rs` and `own.rs`, the user's wallpaper settings and picture file, which call the
//! system and are left out there.

#[cfg(not(test))]
mod choice;
#[cfg(not(test))]
pub use choice::{set_wallpaper, Backdrop, Choice, NONE, OWN};
#[cfg(not(test))]
mod own;
#[cfg(not(test))]
pub use own::Error;
pub mod grid;
pub mod pictures;
pub mod positions;
pub mod shortcut;
#[cfg(test)]
mod tests;
pub mod wallpaper;
