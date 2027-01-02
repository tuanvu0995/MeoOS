//! The Video app without its window: what is played, when, and what is read next. `no_std` with `alloc`, no `unsafe`
//! and no system calls: the file comes in through `c3container::Source`, the decoder through `Decode` and the time as
//! an argument, so all of it is tested on the host (`cargo test`).
//!
//! Layout: `player` keeps the time and the pictures decoded ahead, `frames` stores those pictures, `sound` puts the
//! sound at its place (`pcm` reads the uncompressed kind), `subtitles` holds the texts and which of them is chosen
//! (`compose` joins letters and marks), `volume` the level and the mute, `wire` the messages
//! between the two processes of the app, `resume` where films were left, `label` writes times and names of languages. See docs/apps/video.md.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

extern crate alloc;

pub mod codec;
pub mod compose;
pub mod frames;
pub mod label;
pub mod pcm;
pub mod player;
pub mod resume;
pub mod sound;
pub mod subtitles;
pub mod volume;
pub mod wire;

pub use frames::Frame;
pub use pcm::Pcm;
pub use player::{Decode, Player, Refusal, Trouble};
pub use sound::{DecodeSound, Heard, Lost, Speaker};
pub use subtitles::{Choice, Subtitles};
pub use volume::Volume;

#[cfg(test)]
mod sound_tests;
#[cfg(test)]
mod tests;
