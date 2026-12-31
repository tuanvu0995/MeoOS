//! Search for files (and, in quick search, apps and settings pages) by name. The caller supplies the folders
//! ([`Folders`]) and the fixed entries ([`Entry`]); this crate keeps the names, matches and ranks them.
//! Quick search ranks the best few ([`search`]); the search box of Files takes every match as the walk finds it
//! ([`Finder`]).
//! Nothing is kept on disk and nothing runs in the background: an [`Index`] lives as long as the search box.
#![no_std]
extern crate alloc;

mod finder;
mod index;
mod matching;
pub mod present;
mod search;

pub use finder::Finder;
pub use index::{Folders, Index, Limits};
pub use matching::Query;
pub use search::{search, Entry, Hit, Target};
