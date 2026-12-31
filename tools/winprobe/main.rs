//! The probe of tools/window-list-test.py: an SDK app (third party, permission `windows`) that asks for the list
//! of open windows when told to by a key and prints what it was answered.
#![no_std]
#![no_main]

use meosdk::prelude::*;

extern "C" {
    fn win_list(out: *mut u8, max: i32) -> i32;
    fn win_list_icon(id: i32, out: *mut u8, max: i32) -> i32;
    fn task_sleep(ms: u32);
}

fn list() {
    match meosdk::windows::list() {
        None => println!("probe: list none"),
        Some(all) => {
            println!("probe: list {}", all.len());
            for w in all {
                let icon = meosdk::windows::icon(w.id).map_or(0, |i| i.len());
                println!("probe: win {} app={} name={} active={} icon={}", w.id, w.app_id, w.app_name, w.active, icon);
            }
        }
    }
}

/// The C calls as a hostile program would make them. Every answer must be -1.
fn hostile() {
    let id = meosdk::windows::list().and_then(|w| w.first().map(|w| w.id)).unwrap_or(1);
    let mut buf = vec![0u8; 8192];
    let kernel = 0xFFFF_0000_0000_0000u64 as usize as *mut u8;
    let got = unsafe {
        [win_list(core::ptr::null_mut(), 32), win_list(kernel, 32), win_list(buf.as_mut_ptr(), -1),
         win_list_icon(id, kernel, 16384), win_list_icon(id, buf.as_mut_ptr(), -1), win_list_icon(id, buf.as_mut_ptr(), 10),
         win_list_icon(-1, buf.as_mut_ptr(), 8192)]
    };
    println!("probe: hostile {:?}", got);
}

/// The picture of the first window of `app` (or why there is none), with a sum of its pixels.
fn picture(app: &str) {
    let id = meosdk::windows::list().and_then(|w| w.iter().find(|w| w.app_id == app).map(|w| w.id)).unwrap_or(0);
    match meosdk::windows::thumbnail(id) {
        Ok(t) => {
            let sum = t.pixels.iter().fold(2166136261u32, |h, &p| (h ^ p).wrapping_mul(16777619));
            println!("probe: thumb {}x{} {} sum={}", t.w, t.h, t.pixels.len(), sum);
        }
        Err(why) => println!("probe: thumb none {:?}", why),
    }
}

fn main(_args: Vec<String>) {
    let mut secret = String::new();
    let (mut field, mut visible) = (false, false);
    ui::run("winprobe", 320, 200, |ui| {
        if ui.windows_changed() {
            println!("probe: event");
        }
        match ui.char_typed() {
            Some('l') => list(),
            Some('h') => hostile(),
            Some('t') => picture("winprobe"),
            Some('k') => {
                println!("probe: waiting");
                unsafe { task_sleep(8000) };
                picture("keyapp");
            }
            Some('p') => field = !field,
            Some('v') => visible = !visible,
            Some('w') => {
                println!("probe: waiting");
                unsafe { task_sleep(8000) };
                list();
            }
            _ => {}
        }
        ui.label("l: list, h: hostile calls, w: list after 8 s");
        if field && visible {
            ui.text_input(&mut secret);
        } else if field {
            ui.password_input(&mut secret);
        }
    });
}

meosdk::app!(main);
