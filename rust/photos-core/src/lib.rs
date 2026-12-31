//! photos-core: the parts of the Photos app that are pure logic, kept apart from windows and kernel calls so
//! that they are tested on the host (`cargo test`). The app draws the window, reads and writes files and
//! turns events into calls here. Pixel work is in the `c3pixel` crate.
//!
//! - `folder`: the pictures beside the opened one, in the order next and previous follow.
//! - `view`: zoom and pan, and positions on screen and in the picture.
//! - `crop`: the crop rectangle with a fixed shape.
//! - `edit`: the changes made to a picture, with undo and redo.
//! - `save`: the file written for an edited picture, and its name.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

extern crate alloc;

pub mod crop;
pub mod edit;
pub mod folder;
pub mod save;
pub mod view;
