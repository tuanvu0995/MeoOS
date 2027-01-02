//! TEST PROGRAM, in the image only with `make TESTS=1`: publishes an entry of "what plays" (docs/ui/media-controls.md)
//! and prints the commands it is sent.
//!
//!     mediaprobe TITLE [SECONDS]
//!
//! Stands for a second player next to Music: it shows which app Quick controls and the lock screen pick, and what
//! happens when a player is killed. It plays no sound.
#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;

use meokit::media::{Button, Entry};
use meokit::{println, sys};

meokit::app!(probe);

fn probe(args: Vec<String>) {
    let title = args.get(1).map_or("Probe", String::as_str);
    let seconds: u32 = args.get(2).and_then(|a| a.parse().ok()).unwrap_or(60);
    let mut entry = Entry::new();
    let mut playing = true;
    if !entry.publish(title, "mediaprobe", playing, None) {
        println!("mediaprobe {title}: not taken");
        return;
    }
    let start = sys::now_ms();
    while sys::now_ms().wrapping_sub(start) < seconds * 1000 {
        if let Some(button) = entry.wait(500) {
            println!("mediaprobe {title}: {button:?}");
            if button == Button::PlayPause {
                playing = !playing;
                entry.publish(title, "mediaprobe", playing, None);
            }
        }
    }
}
