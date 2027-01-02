//! thumbs: previews of picture files, decoded by a separate process.
//!
//! A folder can hold any downloaded file, so a program that shows previews does not decode them itself. It
//! hands the bytes of a file to a helper process that has no file rights and gets pixels back.
//!
//! - `protocol`: the bytes on the two pipes.
//!
//! A picture file is sent whole, for a preview (`Kind::Picture`) or for what it says about itself
//! (`Kind::Details`). A song or a video is not: its helper asks for the ranges it needs.
//! - `client`: what the program uses: what is wanted, in which order, time limits, checks and the cache.
//!   It does no input or output, so it never blocks an event loop.
//! - `driver`: starts the helper and moves the bytes, for a program that does not want to do that itself.
//! - `server`: what a helper does with a request.
//!
//! Design and how to use it: docs/apps/images.md.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

extern crate alloc;

mod cache;
pub mod client;
pub mod driver;
pub mod protocol;
pub mod server;

pub use c3pixel::Picture;
pub use client::{Client, Key, State};
pub use protocol::{Details, Failure, Kind, Media};
