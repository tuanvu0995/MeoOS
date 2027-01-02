//! c3video: from decoded video pictures to the screen, at the right moment. `no_std` with `alloc`, no
//! dependencies, no `unsafe`, no floating point, no kernel calls, so the whole crate is tested on the host
//! (`cargo test`).
//!
//! Layout: `picture` describes what a decoder hands out (planes of Y, U and V samples and how to read them),
//! `convert` turns such a picture into XRGB8888 at any size and rotation in one pass,
//! `clock` keeps the time of the film and chooses the picture to show. See docs/apps/video.md.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

extern crate alloc;

pub mod clock;
pub mod convert;
pub mod picture;

pub use clock::{choose, Choice, Clock};
pub use convert::{fit, Converter};
pub use picture::{Matrix, Picture, Plane, Samples};
