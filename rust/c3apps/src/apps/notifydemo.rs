//! Notification example: `notifydemo` opens a window with one button per kind,
//! `notifydemo [info|success|warning|error] <title> [body]` posts once.
//! `notifydemo --muted [name]` prints its own mute state, or that of a system poster (for the tests).
use meokit::notify::{is_muted, is_self_muted, notify, notify_kind, Kind, Poster};
use meokit::ui;
use alloc::string::String;
use alloc::vec::Vec;

const KINDS: [(Kind, &str); 4] =
    [(Kind::Info, "info"), (Kind::Success, "success"), (Kind::Warning, "warning"), (Kind::Error, "error")];

pub fn main(args: Vec<String>) {
    if args.len() > 1 && args[1] == "--muted" {
        let muted = match args.get(2) {
            Some(name) => is_muted(&Poster { name: name.clone(), system: true }),
            None => is_self_muted(),
        };
        meokit::println!("muted: {}", muted);
        return;
    }
    if args.len() > 1 {
        // a first word that names a kind is the kind, unless it is the only word (then it is the title)
        let kind = KINDS.iter().find(|k| k.1 == args[1] && args.len() > 2).map(|k| k.0);
        let t = if kind.is_some() { 2 } else { 1 };
        let body = args.get(t + 1).map(|s| s.as_str()).unwrap_or("");
        let r = notify_kind(kind.unwrap_or_default(), &args[t], body);
        meokit::println!("notifydemo: {:?}", r);
        return;
    }
    let mut n = 0;
    let mut last = String::new();
    ui::run("Notify demo", 360, 130, |ui| {
        ui.row(|ui| {
            for (kind, name) in KINDS {
                if ui.button(name) {
                    n += 1;
                    let r = notify_kind(kind, "Hello from Rust", &alloc::format!("Notification {} ({})", n, name));
                    last = alloc::format!("{:?}", r);
                }
            }
        });
        ui.row(|ui| {
            if ui.button("Send 10") {
                let ok = (0..10).filter(|i| notify("Flood", &alloc::format!("message {}", i)).is_ok()).count();
                last = alloc::format!("{} of 10 accepted", ok);
            }
        });
        ui.muted(&last);
    });
}
