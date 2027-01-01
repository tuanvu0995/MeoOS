//! The apps. Each one is a module with `pub fn main(args: Vec<String>)`; src/bin/<name>.rs turns it into a
//! program that runs as a process of its own (`meokit::app!`). Its windows are closed when it ends.

pub mod archiver;
pub mod arctool;
pub mod clock;
pub mod counter;
pub mod desktop;
pub mod explorer;
pub mod explorer_preview;
pub mod explorer_trash;
pub mod filechooser;
pub mod sharedialog;
pub mod hello;
pub mod keyapp;
mod keyapp_store;
mod keyask;
pub mod info;
pub mod nettest;
pub mod notes;
pub mod notifydemo;
pub mod permd;
pub mod photos;
pub mod prefs;
pub mod prefs_update;
pub mod privacy;
pub mod sandboxdemo;
pub mod ssh;
pub mod ssh_proc;
pub mod sticky;
pub mod taskmgr;
pub mod terminal;
pub mod terminal_vt;
pub mod text_editor;
pub mod trashclean;
pub mod uigallery;
pub mod tabsdemo;
