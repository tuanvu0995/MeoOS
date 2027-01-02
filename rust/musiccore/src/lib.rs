//! The part of the Music app without a screen or sound. It has no OS calls: it builds for the host
//! (`cargo test`) and for MeoOS unchanged. The files it reads and writes are described in docs/apps/music.md.
//!
//! | Module | For |
//! |---|---|
//! | [`library`] | the songs, kept small in memory, and the index file |
//! | [`scan`] | brings the library up to date with the folders on disk |
//! | [`views`] | albums, artists, sorted songs, search |
//! | [`playlist`] | M3U8 files |
//! | [`queue`] | what plays next: shuffle, repeat, "Play next" |
//! | [`history`] | favourites and play counts, and the lists made from them |
//! | [`session`] | what was playing when the app ended |
//!
//! Every parser takes bytes that may be damaged: it skips what it cannot read and never panics.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

extern crate alloc;

pub mod history;
pub mod library;
pub mod path;
pub mod playlist;
pub mod queue;
mod records;
pub mod scan;
pub mod session;
pub mod views;

pub use library::{Library, Song, SongId, Text};
