//! TEST PROGRAM, in the image only with `make TEST=1`: a window that takes dropped files with `accept_files` and
//! prints what it got (tests/cases/44_drag_drop.py installs it as a sandboxed app).
#![no_std]
#![no_main]

extern crate alloc;

use alloc::vec::Vec;
use alloc::string::String;
use meokit::{println, ui};

fn start(_args: Vec<String>) {
    ui::run("Drop probe", 240, 160, |ui| {
        let all = ui::Rect { x: 0, y: 0, w: ui.w, h: ui.h };
        if let Some(items) = ui.accept_files(all, ui::DragWord::Open, |name| name.ends_with(".txt")) {
            for item in items {
                let (name, path) = (String::from(item.name()), String::from(item.path().unwrap_or("-")));
                let mut data = [0u8; 16];
                let read = item.open().and_then(|mut f| f.read(&mut data).ok()).unwrap_or(0);
                println!("droptest: name={} path={} data=[{}]", name, path, core::str::from_utf8(&data[..read]).unwrap_or("?"));
            }
        }
        ui.label("Drop files here.");
    });
}

meokit::app!(start);
