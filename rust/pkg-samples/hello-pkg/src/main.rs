//! Sample third-party app: a program of its own, installed from a signed package, not part of the system image.
//! It opens a window and shows a text file that came in the same package (read-only, next to the program).
#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;
use meokit::{alarm, fs, ui};

#[cfg(feature = "restricted")]
meokit::app_manifest!([
    meokit::sandbox::Permission::Network,
    meokit::sandbox::Permission::NetListen,
    meokit::sandbox::Permission::Input, // a vendor-only one, for the installer's refusal
]);

/// The id this program is packaged under: its folder is /data/apps/<id>.
const ID: &str = match option_env!("PKG_ID") {
    Some(id) => id,
    None => "hello-pkg",
};

/// Print the ids the kernel lists for this app, then the result codes of info, icon and remove for each id given.
#[cfg(feature = "restricted")]
fn probe(ids: &[String]) {
    use core::ffi::{c_char, c_int, c_uint};
    extern "C" {
        fn pkg_list(index: c_int, out: *mut u8) -> c_int;
        fn pkg_info(id: *const c_char, out: *mut u8) -> c_int;
        fn pkg_icon(id: *const c_char, icon: *mut u8) -> c_int;
        fn pkg_remove(id: *const c_char, flags: c_uint) -> c_int;
    }
    let mut out = alloc::vec![0u8; 16384]; // more than struct pkg_info or an icon
    let mut index = 0;
    while unsafe { pkg_list(index, out.as_mut_ptr()) } == 0 {
        // struct pkg_info begins with the id, a string
        let id = out.split(|&b| b == 0).next().unwrap_or_default();
        meokit::println!("listed {}", String::from_utf8_lossy(id));
        index += 1;
    }
    for id in ids {
        let mut name = Vec::from(id.as_bytes());
        name.push(0);
        let name = name.as_ptr() as *const c_char;
        let (info, icon) = unsafe { (pkg_info(name, out.as_mut_ptr()), pkg_icon(name, out.as_mut_ptr())) };
        // refused by the permission check, whatever the id is
        let remove = unsafe { pkg_remove(name, 0) };
        meokit::println!("probe {} info={} icon={} remove={}", id, info, icon, remove);
    }
}

/// Try to open a server on a TCP port and print the result of listen (0, or a negative errno).
#[cfg(feature = "restricted")]
fn listen() {
    use core::ffi::c_int;
    extern "C" {
        fn c3_socket(kind: c_int) -> c_int;
        fn c3_bind(fd: c_int, ip: u32, port: u16) -> c_int;
        fn c3_listen(fd: c_int, backlog: c_int) -> c_int;
    }
    let result = unsafe {
        match c3_socket(1) {
            fd if fd < 0 => fd,
            fd => match c3_bind(fd, 0, 4005) {
                0 => c3_listen(fd, 1),
                failed => failed,
            },
        }
    };
    meokit::println!("listen={}", result);
}

/// Set an alarm one day ahead under `key`, if one is given, then print the keys of this app's alarms. An
/// app's alarms need no permission; the package test uses this to see what a removal leaves behind.
fn remind(key: Option<&String>) {
    if let Some(key) = key {
        let kind = alarm::Kind::Relative { seconds: 86_400 };
        if let Err(e) = alarm::set(&alarm::Alarm::new(key, kind, "Hello again")) {
            meokit::println!("reminder not set: {:?}", e);
        }
    }
    match alarm::list() {
        Ok(list) => {
            meokit::println!("reminders: {}", list.len());
            for entry in list {
                meokit::println!("reminder {}", entry.alarm.key);
            }
        }
        Err(e) => meokit::println!("reminders not listed: {:?}", e),
    }
}

fn run(args: Vec<String>) {
    #[cfg(feature = "restricted")]
    if args.get(1).map(String::as_str) == Some("--probe") {
        return probe(&args[2..]);
    }
    #[cfg(feature = "restricted")]
    if args.get(1).map(String::as_str) == Some("--listen") {
        return listen();
    }
    if args.get(1).map(String::as_str) == Some("--remind") {
        return remind(args.get(2));
    }
    let greeting = fs::read_to_string(&alloc::format!("/data/apps/{}/res/greeting.txt", ID)).unwrap_or_else(|_| String::from("(resource file missing)"));
    let mut clicks = 0;
    ui::run("Hello Package", 340, 170, |ui| {
        ui.bold("Installed from a .c3pkg");
        ui.label(greeting.trim());
        ui.row(|ui| {
            if ui.primary_button("Click me") {
                clicks += 1;
            }
        });
        ui.muted(&alloc::format!("Clicked {} times", clicks));
    });
}

meokit::app!(run);
