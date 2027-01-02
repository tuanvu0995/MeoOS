//! Printing for apps. An app gives its pages as a [`Source`] and calls `dialog::print`, or its lines as
//! [`text::Lines`] and calls `dialog::print_text` (feature `dialog`); the dialog lays them out on sheets of
//! paper, shows them and writes a PDF file (docs/apps/print.md).
//!
//! The only destination so far is "Save as PDF". A printer is another consumer of the same composed sheets
//! (`compose::sheet`), so it needs no change in the apps.
//!
//! Lengths on paper are in hundredths of a point (1/7200 inch), pictures in pixels of 0x00RRGGBB.
#![no_std]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;

pub mod compose;
#[cfg(feature = "dialog")]
pub mod dialog;
pub mod pdf;
pub mod setup;
pub mod text;
mod ttf;

/// The pages of a document, as an app gives them to the dialog.
pub trait Source {
    /// The name of the document, usually its file name.
    fn name(&self) -> &str;
    /// The number of pages, at least 1.
    fn pages(&self) -> usize;
    /// The page the user is looking at, from 0.
    fn current(&self) -> usize {
        0
    }
    /// The folder of the document, where "Save as" starts; empty for the user's documents.
    fn folder(&self) -> String {
        String::new()
    }
    /// Width and height of a page in hundredths of a point.
    fn size(&self, page: usize) -> (u32, u32);
    /// The whole page drawn into `width * height` pixels, row by row. `None`: it can't be drawn.
    fn render(&mut self, page: usize, width: u32, height: u32) -> Option<Vec<u32>>;
}
