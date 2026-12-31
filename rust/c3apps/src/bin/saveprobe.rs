//! TEST PROGRAM, in the image only with `make TEST=1`: asks the file chooser where to save, with two formats,
//! and prints the answer (tests/cases/42_save_as.py).
//!
//!     saveprobe NAME FORMAT QUALITY
#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;
use meokit::chooser::{self, Answer, Chooser, Format};
use meokit::{println, ui};

const FORMATS: [Format; 2] =
    [Format { label: "JPEG", ext: "jpg", quality: true }, Format { label: "PNG", ext: "png", quality: false }];

fn start(args: Vec<String>) {
    let name = args.get(1).map_or("probe", String::as_str);
    let format = args.get(2).and_then(|a| a.parse().ok()).unwrap_or(0);
    let quality = args.get(3).and_then(|a| a.parse().ok()).unwrap_or(85);
    let mut asked: Option<Chooser> = None;
    ui::run("Save probe", 640, 440, |ui| {
        ui.label("Asking where to save.");
        if asked.is_none() {
            match chooser::choose_save_as(ui, "", name, &FORMATS, format, quality) {
                Ok(c) => asked = Some(c),
                Err(_) => {
                    println!("saveprobe: no chooser");
                    ui.close();
                }
            }
        }
        match asked.as_mut().and_then(|c| c.poll(ui)) {
            Some(Answer::Chosen(c)) => {
                println!("saveprobe: {} format={} quality={}", c.path(), c.format(), c.quality());
                ui.close();
            }
            Some(Answer::Cancelled) => {
                println!("saveprobe: cancelled");
                ui.close();
            }
            None => {}
        }
    });
}

meokit::app!(start);
