//! Video: plays one film in a window. What is played when is in `video-core`, which is tested on the host; here are the
//! files, the decoders, the two processes and the windows.
//!
//!     video [--stats] [PATH]
//!     video --bench frames|clock|shown PATH
//!
//!     video --previews
//!
//! `--stats` prints how many pictures were shown and dropped when the film ends (docs/apps/video.md, "Cost").
//!
//! The program runs as two processes, because a film is a stranger's file (docs/apps/video.md, "Reading strangers'
//! files"). `front` is the one that was started: it opens files and parses none of them. It starts `player`, which
//! gives up its rights and only then reads; `video_core::wire` is all they say to each other.
//!
//! Layout: `front/` the front part (`files`, `probe` for the size of a film, `child` for the player process);
//! `player` starts up and restricts itself, `view` is its window, `bar`, `menu` and `picture` what is in it, `film`
//! the opened file, `decoder` joins the decoders to the player of `video-core` and `speaker` the loudspeaker;
//! `refusal` is the dialog for a file that cannot be played. `remote` is the player's end of the codec add-on's
//! decoder programs, `front/addon` starts them, and `raw` has the calls of the system that both need. `previews` is the helper without a window for Files.
#![no_std]
#![no_main]

extern crate alloc;

mod bar;
mod decoder;
mod film;
mod front;
mod menu;
mod picture;
mod player;
mod previews;
mod raw;
mod refusal;
mod remote;
mod speaker;
mod view;

use alloc::string::String;
use alloc::vec::Vec;

fn start(args: Vec<String>) {
    match args.get(1).map(String::as_str) {
        Some("--previews") => previews::serve(),
        Some(player::ARGUMENT) => player::run(&args[2..]),
        _ => front::run(&args[1..]),
    }
}

meokit::app!(start);
// Each launch is its own pair of processes. With one instance, a file opened while a film plays would be handed to
// the window that exists, which is the player's: a restricted process cannot take it, and it would be lost.
meokit::app_manifest!([], multiple_instances);
