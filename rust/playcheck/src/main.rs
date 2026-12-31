//! TEST PROGRAM, in the image only with `make TESTS=1`: plays song files through the Music app's engine, without
//! a window, and says what it saw.
//!
//! usage: playcheck [-s <ms>] <file>...
//!
//! The files follow one another as in an album. `-s` starts the first one at that place. Prints a line when each
//! song begins and a last line: "playcheck: done ..." with the wall time, the time spent inside the engine and
//! how often the stream ran dry.
#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;

use music::engine::{Engine, Event, Feed};
use music::source::open_song;
use meokit::{println, sys};
use songfile::Song;

struct List {
    files: Vec<String>,
    /// The file that is heard.
    at: usize,
}

impl Feed for List {
    fn following(&mut self) -> Option<(u32, Song)> {
        let next = self.at + 1;
        let song = open_song(self.files.get(next)?).ok()?;
        Some((next as u32, song))
    }
}

fn run(mut args: Vec<String>) {
    args.remove(0);
    let mut from = 0;
    if args.first().is_some_and(|a| a == "-s") && args.len() > 2 {
        from = args[1].parse().unwrap_or(0);
        args.drain(..2);
    }
    let Some(first) = args.first() else {
        println!("usage: playcheck [-s <ms>] <file>...");
        return;
    };
    let song = match open_song(first) {
        Ok(song) => song,
        Err(e) => return println!("playcheck: {first}: {e:?}"),
    };
    let mut engine = Engine::new();
    let start = sys::now_ms();
    if let Err(e) = engine.play(0, song, from) {
        return println!("playcheck: no sound: {e:?}");
    }
    println!("playcheck: song 0, {} ms", engine.position_ms().1);
    let mut list = List { files: args, at: 0 };
    let mut events = Vec::new();
    let mut inside = 0;
    loop {
        let before = sys::now_ms();
        let wait = engine.pump(&mut list, &mut events);
        inside += sys::now_ms().wrapping_sub(before);
        for event in events.drain(..) {
            match event {
                Event::Began(n) => {
                    list.at = n as usize;
                    println!("playcheck: song {n} at {} ms", sys::now_ms().wrapping_sub(start));
                }
                Event::Broken(n) => println!("playcheck: song {n} is damaged"),
                Event::Finished => {}
            }
        }
        let Some(wait) = wait else { break };
        sys::sleep_ms(wait);
    }
    println!(
        "playcheck: done in {} ms, {} ms inside the engine, ran dry {} times",
        sys::now_ms().wrapping_sub(start),
        inside,
        engine.gaps()
    );
}

meokit::app!(run);
