//! The `sample` app: shows that an app folder is all a new app needs (docs/development/app-layout.md).
#![no_std]
#![no_main]
extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;
use meokit::handoff::{self, Payload, Verb};
use meokit::ui;

fn run(_args: Vec<String>) {
    let mut clicks: u32 = 0;
    // what the last hand-off call answered, for the tests to read
    let mut said = String::new();
    ui::run("Sample", 420, 190, |ui| {
        ui.title(&alloc::format!("{} {}", clicks, said));
        ui.row(|ui| {
            if ui.primary_button("Click") {
                clicks = clicks.saturating_add(1);
            }
            // a system app as the sender of a hand-off: no sheet where one app takes it (tests/cases/46_handoff.py)
            if ui.button("Hand off") {
                let _ = handoff::send(Verb::Open, "text/x-handoff", None, Payload::Data(b"sample"));
            }
        });
        // cards for Contacts (tests/cases/48_contacts_handoff.py): one to add, two to add, one to open
        ui.row(|ui| {
            if ui.button("Add card") {
                said = alloc::format!("add-card {:?}", handoff::send(Verb::Add, "text/vcard", Some("contacts"), Payload::Data(CARD_ONE)));
            }
            if ui.button("Add cards") {
                said = alloc::format!("add-cards {:?}", handoff::send(Verb::Add, "text/vcard", Some("contacts"), Payload::Data(CARDS_TWO)));
            }
            if ui.button("Open card") {
                said = alloc::format!("open-card {:?}", handoff::send(Verb::Open, "text/vcard", Some("contacts"), Payload::Data(CARD_ONE)));
            }
        });
        ui.row(|ui| {
            if ui.button("Empty card") {
                said = alloc::format!("empty-card {:?}", handoff::send(Verb::Add, "text/vcard", Some("contacts"), Payload::Data(b"no card here\r\n")));
            }
            if ui.button("Broken card") {
                said = alloc::format!("broken-card {:?}", handoff::send(Verb::Add, "text/vcard", Some("contacts"), Payload::Data(CARD_BROKEN)));
            }
        });
    });
}

const CARD_ONE: &[u8] = b"BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Sam Carter\r\nN:Carter;Sam;;;\r\nEMAIL;TYPE=work:sam@example.com\r\nEND:VCARD\r\n";
const CARD_BROKEN: &[u8] = b"BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Broken Person\r\n";
const CARDS_TWO: &[u8] = b"BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Sam Carter\r\nEND:VCARD\r\nBEGIN:VCARD\r\nVERSION:3.0\r\nFN:Ira Novak\r\nEND:VCARD\r\n";

meokit::app!(run);
