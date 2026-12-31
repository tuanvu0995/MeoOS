//! The system apps of MeoOS. Every app is built as a program of its own (src/bin) that runs as a user process;
//! this library is linked into each of them. The kernel bindings and the c3ui toolkit are the `meokit` crate
//! (rust/meokit), used here the way an app from outside would use it.
#![no_std]
#![allow(clippy::needless_range_loop)]

extern crate alloc;

/// `crate::sys` for the Terminal's screen model, which the host tests build against a stand-in of their own.
pub(crate) use meokit::sys;

/// The alarm and time zone table modules live in meokit; `crate::alarm` and `crate::tz` name them here too.
pub use meokit::{alarm, tz};

pub mod app_names;
pub mod assoc;
pub mod assoc_rules;
pub mod clock;
pub mod copyjob;
pub mod diskfs;
pub mod drag_rules;
pub mod pins;
pub mod eol;
pub mod notestate;
pub mod notestore;
pub mod picture_file;
pub mod realpx;
pub mod arcfs;
pub mod arcpath;
pub mod shtools_os;
pub mod msh_os;
/// Sound for apps: the crate `rust/c3audio`.
pub use c3audio as audio;
pub mod recorder;
pub mod fileinfo;
pub mod find;
pub mod languages;
pub mod files_rules;
pub mod tablist;
pub mod folder;
pub mod drives;
pub mod drives_rules;
pub mod previews;
pub mod loginitems;
pub mod transfers;
pub mod desktop;
pub mod pty;
pub mod trash;
pub mod trash_rules;
pub mod undo;
pub mod taskmodel;
pub use pkgcore::pkg;
pub mod zonepick;
pub mod wav;

pub mod apps;
