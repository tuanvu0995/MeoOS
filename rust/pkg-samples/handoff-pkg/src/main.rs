//! Test program of the hand-off between apps (docs/apps/handoff.md): it sends to itself and writes what happens to
//! `log` in its data folder, which tests/cases/46_handoff.py reads.
#![no_std]
#![no_main]

extern crate alloc;

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::handoff::{self, Content, Payload, Verb};
use meokit::{fs, sandbox, ui};

meokit::app_manifest!([meokit::sandbox::Permission::Contacts]);

const TYPE: &str = "text/x-handoff";

/// Two events for Calendar (tests/cases/46_handoff.py): a new one without a `UID`, and an invitation with one.
const EVENT: &[u8] = b"BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nSUMMARY:Standup\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";
const INVITE: &[u8] = b"BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:review@test\r\nDTSTART:20261217T100000\r\n\
SUMMARY:Review\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";

fn send_calendar(name: &str, verb: Verb, data: &[u8]) {
    log(&format!("{name} {:?}", handoff::send(verb, "text/calendar", None, Payload::Data(data))));
}

fn log(line: &str) {
    let Some(dir) = sandbox::data_dir() else { return };
    if let Ok(mut f) = fs::File::open(&fs::join(&dir, "log"), fs::Mode::Append) {
        let _ = f.write_all(format!("{line}\n").as_bytes());
    }
}

/// Fetches until nothing is left, as docs/apps/handoff.md says; the last answer is logged too.
fn take() {
    loop {
        match handoff::take() {
            Ok(item) => {
                let (kind, data) = match item.content {
                    Content::Data(d) => ("data", d),
                    Content::File(mut f) => {
                        let mut buf = [0u8; 64];
                        let n = f.read(&mut buf).unwrap_or(0);
                        // the descriptor is read only
                        let kind = if f.write_all(b"x").is_ok() { "writable-file" } else { "file" };
                        (kind, Vec::from(&buf[..n]))
                    }
                };
                let verb = if item.verb == Verb::Add { "add" } else { "open" };
                log(&format!("took {verb} {} from {} {kind} {}", item.mime, item.source, String::from_utf8_lossy(&data)));
            }
            Err(e) => {
                log(&format!("take {e:?}"));
                return;
            }
        }
    }
}

/// What the system refuses whatever the moment, and a send with no click behind it.
fn refusals(dir: &str) {
    let big = alloc::vec![0u8; handoff::DATA_MAX + 1];
    log(&format!("no-click {:?}", handoff::send(Verb::Open, TYPE, None, Payload::Data(b"x"))));
    log(&format!("bad-type {:?}", handoff::send(Verb::Open, "Text/*", None, Payload::Data(b"x"))));
    log(&format!("empty {:?}", handoff::send(Verb::Open, TYPE, None, Payload::Data(b""))));
    log(&format!("too-large {:?}", handoff::send(Verb::Open, TYPE, None, Payload::Data(&big))));
    log(&format!("bad-target {:?}", handoff::send(Verb::Open, TYPE, Some("../x"), Payload::Data(b"x"))));
    if let Ok(f) = fs::File::open(&fs::join(dir, "writable"), fs::Mode::ReadWrite) {
        log(&format!("writable {:?}", handoff::send(Verb::Open, TYPE, None, Payload::File(&f))));
    }
}

fn send_file(dir: &str) {
    let path = fs::join(dir, "note");
    let _ = fs::write(&path, b"from a file");
    match fs::File::open(&path, fs::Mode::Read) {
        Ok(f) => log(&format!("send-file {:?}", handoff::send(Verb::Add, TYPE, None, Payload::File(&f)))),
        Err(e) => log(&format!("open {e:?}")),
    }
}

fn contacts() {
    let dir = format!("{}/.appdata/contacts", sandbox::home_dir());
    match fs::read_to_string(&format!("{dir}/1.vcf")) {
        Ok(text) => log(&format!("contacts read {}", text.trim())),
        Err(e) => log(&format!("contacts refused {}", e.0)),
    }
    let written = fs::write(&format!("{dir}/2.vcf"), b"x").is_ok();
    let listed = fs::read_dir(&format!("{}/.appdata", sandbox::home_dir())).is_ok();
    log(&format!("contacts written={written} appdata-listed={listed}"));
}

fn run(_args: Vec<String>) {
    let dir = sandbox::data_dir().unwrap_or_default();
    refusals(&dir);
    take();
    ui::run("Handoff Test", 260, 230, |ui| {
        if ui.handoff_requested() {
            take();
        }
        if ui.primary_button("Send data") {
            log(&format!("send-data {:?}", handoff::send(Verb::Open, TYPE, None, Payload::Data(b"hello"))));
        }
        if ui.primary_button("Send file") {
            send_file(&dir);
        }
        if ui.primary_button("Send unknown") {
            log(&format!("send-unknown {:?}", handoff::send(Verb::Open, "text/x-none", None, Payload::Data(b"x"))));
        }
        if ui.primary_button("Send event") {
            send_calendar("send-event", Verb::Add, EVENT);
        }
        if ui.primary_button("Send invite") {
            send_calendar("send-invite", Verb::Open, INVITE);
        }
        if ui.primary_button("Contacts") {
            contacts();
        }
    });
}

meokit::app!(run);
