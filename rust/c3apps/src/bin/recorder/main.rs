//! The `recorder` app, "Voice Recorder": records the microphone into `<home>/Recordings` and plays the
//! recordings back (docs/system/audio-design.md, "Voice Recorder"). `window.rs` draws and `engine.rs` owns the
//! sound streams in a thread of its own; names, list and recording rules are in `c3apps::recorder`.
#![no_std]
#![no_main]
extern crate alloc;

mod engine;
mod window;

use alloc::string::String;
use alloc::vec::Vec;

fn run(_args: Vec<String>) {
    window::run();
}

meokit::app!(run);
