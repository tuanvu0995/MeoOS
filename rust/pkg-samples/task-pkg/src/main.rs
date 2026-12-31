//! A sample app with a background task. The task is this same program: the service manager starts it by its
//! path in the package, a person by the app's name. It has no window and only says that it runs; what it prints
//! goes to the task's log.
#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int};
use meokit::sys;
use meokit::ui;

meokit::app_manifest!([meokit::sandbox::Permission::Background]);

extern "C" {
    fn win_create(title: *const c_char, w: c_int, h: c_int) -> c_int;
}

fn task() -> ! {
    meokit::println!("task running as uid {}", sys::uid());
    // a task never gets a window, so it can never put a question on the screen
    let window = unsafe { win_create(b"task\0".as_ptr() as *const c_char, 100, 100) };
    meokit::println!("window: {}", if window < 0 { "refused" } else { "opened" });
    loop {
        sys::sleep_ms(1000);
    }
}

fn run(args: Vec<String>) {
    if args.first().is_some_and(|a| a.starts_with("/data/apps/")) {
        task();
    }
    ui::run("Task Package", 340, 120, |ui| {
        ui.bold("An app with a background task");
        ui.muted("Allow it in Settings, Privacy");
    });
}

meokit::app!(run);
