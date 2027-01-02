//! `trash-clean`: removes what has been in the user's Trash for more than 30 days, once, and ends. No window.
//! It runs as the signed-in user and cleans that user's trashes only. The decision is `trash::clean`
//! (docs/system/trash.md, "Automatic cleaning"); this file only collects what the system knows.
//!
//! Exit code 0 also when there was nothing to do (the setting is off, the clock is not set or is before
//! the build date); 1 only when something that should have been removed could not be.
use meokit::println;
use meokit::sandbox;
use meokit::settings;
use meokit::sys;
use crate::trash::clean::{self, Clock};
use crate::trash::{KernelFs, Trash};
use crate::tz::Table;
use crate::zonepick;
use alloc::string::String;
use alloc::vec::Vec;

pub fn main(_args: Vec<String>) -> i32 {
    let home = sandbox::home_dir();
    if !home.starts_with('/') {
        println!("trash-clean: no home directory");
        return 1;
    }
    let mut zone = settings::get_string("time.zone").unwrap_or_default();
    // the cleaner reads offsets: a zone name becomes today's offset (info files hold local time)
    if zone.contains('/') {
        let table = settings::time_zone_table().unwrap_or_default();
        if let Some(offset) = Table::new(&table).and_then(|t| zonepick::offset_text(&t, &zone, settings::now_utc())) {
            zone = offset;
        }
    }
    let clock = Clock {
        utc: settings::now_utc(),
        zone: &zone,
        build_date: sys::build_day(),
    };
    let trash = Trash::new(KernelFs, &home, sys::uid());
    match clean::auto_clean(&trash, settings::get_bool(clean::SETTING, true), &clock) {
        Ok(0) => 0,
        Ok(n) => {
            println!("trash-clean: {} item{} removed", n, if n == 1 { "" } else { "s" });
            0
        }
        Err(e) => {
            println!("trash-clean: {:?}", e);
            1
        }
    }
}
