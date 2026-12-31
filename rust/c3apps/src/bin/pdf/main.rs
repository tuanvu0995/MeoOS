//! The `pdf` program (PDF, a process of its own): shows a document and prints it. `view` is the window, `doc` the
//! render helper `pdfrender` that draws the pages, `layout` where they stand.
#![no_std]
#![no_main]
extern crate alloc;

mod doc;
mod layout;
mod view;

meokit::app!(view::main);
// one window per document; opening a file that a window already shows raises that window (Ui::set_document)
meokit::app_manifest!([], multiple_instances);
