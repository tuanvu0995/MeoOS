//! The `camera` app: the live picture of a camera and photos of it (docs/apps/camera-design.md, "The Camera app").
//! `window.rs` draws, `session.rs` holds the camera, `photos.rs` writes and reads the photo files.
#![no_std]
#![no_main]
extern crate alloc;

mod photos;
mod session;
mod window;

use alloc::string::String;
use alloc::vec::Vec;

fn run(args: Vec<String>) {
    // the arguments start with the program's name
    if !args.iter().any(|a| a.ends_with("--raise")) && window::hand_over() {
        return;
    }
    window::run();
}

meokit::app!(run);
