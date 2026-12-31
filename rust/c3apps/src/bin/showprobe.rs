//! TEST PROGRAM, in the image only with `make TEST=1`: opens its arguments when it starts, holds them, asks Files
//! to show them with `sys::show_in_files`, and prints what it was told (tests/cases/45_show_in_files.py installs it as a sandboxed
//! app). Typed keys: `1`-`9` shows that argument; `t` shows the first one twice at once; `d` shows it shortly after
//! the key press, so that the test can take the focus away or lock the screen in between; `s` shows it too long
//! after the key press.
#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs::{File, Mode};
use meokit::{println, sys, ui};

/// The delay after `d`: within the second the system gives a key press.
const SHORT_MS: u32 = 700;
/// The delay after `s`: beyond it.
const LONG_MS: u32 = 1800;

/// File n of those opened at the start, `-` when it could not be opened (the system call never sees it).
fn show(files: &[Option<File>], n: usize) {
    if let Some(file) = files.get(n) {
        let answer = match file {
            Some(file) if sys::show_in_files(file) => "ok",
            Some(_) => "refused",
            None => "-",
        };
        println!("showprobe: {} {}", n + 1, answer);
    }
}

fn start(args: Vec<String>) {
    let files: Vec<Option<File>> = args.iter().skip(1).map(|path| File::open(path, Mode::Read).ok()).collect();
    let mut at: Option<u32> = None;
    ui::run("Show probe", 240, 160, |ui| {
        match ui.char_typed() {
            Some(c @ '1'..='9') => show(&files, c as usize - '1' as usize),
            Some('t') => {
                show(&files, 0);
                show(&files, 0);
            }
            Some('d') => at = Some(ui.now.wrapping_add(SHORT_MS)),
            Some('s') => at = Some(ui.now.wrapping_add(LONG_MS)),
            _ => {}
        }
        if let Some(t) = at {
            let left = t.wrapping_sub(ui.now) as i32;
            if left <= 0 {
                at = None;
                show(&files, 0);
            } else {
                ui.request_frame_in(left as u32);
            }
        }
        ui.label("1-9: show that path.");
    });
}

meokit::app!(start);
// for the test to grant and take back
meokit::app_manifest!([meokit::sandbox::Permission::Documents]);
