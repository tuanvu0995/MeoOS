//! capture-core: the parts of the Capture app that are pure logic, kept apart from windows and kernel calls
//! so that they are tested on the host (`cargo test`). The app itself (control bar, selection overlay,
//! countdown, thumbnail) is built on top of this in `c3apps`; pixel work is in the `c3pixel` crate.
//!
//! - `name`: where a screenshot is saved and what the file is called.
//! - `select`: the area selection (drag, handles, move, nudge) and picking a window under the pointer.
//!
//! Design: docs/apps/capture-design.md.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

extern crate alloc;

pub mod name;
pub mod select;

pub use c3pixel::Rect;
