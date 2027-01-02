//! The questions, the file chooser, the context menus and the progress of an import.

use super::{App, Next};
use crate::book;
use crate::incoming::{self, Incoming};
use crate::outgoing;
use vcard::Card;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::chooser::{self, Answer, Chooser, Filter};
use meokit::{fs, handoff, sys};
use meokit::process;
use meokit::ui::Ui;

/// The largest file an import reads.
const MAX_IMPORT_BYTES: usize = 4 * 1024 * 1024;
/// Contacts written in one frame of an import.
const BATCH: usize = 10;
const FILTER: Filter = Filter::Only("vCard", "vcf");

/// What is being asked or done; the target is captured when it starts.
pub enum Modal {
    None,
    Delete(String),
    Discard(Next),
    PickImport(Option<Chooser>),
    /// The new contacts of a file, and how many of it are already here or cannot be read.
    Import { cards: Vec<Card>, skipped: usize, bad: usize },
    Importing { cards: Vec<Card>, done: usize },
    PickExport { file: Option<String>, chooser: Option<Chooser> },
    Message(String),
    RowMenu(String, i32, i32),
    AddField(i32, i32),
}

impl App {
    /// Reads a `.vcf` file and asks before anything is added.
    pub(super) fn ask_import(&mut self, path: &str) {
        let data = match fs::read_limited(path, MAX_IMPORT_BYTES) {
            Ok(data) => data,
            Err(e) if e == fs::Error::TOO_BIG => {
                self.modal = Modal::Message("The file is over 4 MB.".into());
                return;
            }
            Err(e) => {
                self.modal = Modal::Message(e.message());
                return;
            }
        };
        let parsed = vcard::parse(&data);
        self.offer_import(parsed.cards, parsed.bad);
    }

    /// Asks before the cards of a file, or of what was handed over, are added. Those already here are left out.
    pub(super) fn offer_import(&mut self, found: Vec<Card>, bad: usize) {
        let mut cards: Vec<Card> = Vec::new();
        let mut skipped = 0;
        for card in found {
            let here = self.store.contacts.iter().any(|c| book::duplicate(&c.card, &card));
            if here || cards.iter().any(|c| book::duplicate(c, &card)) {
                skipped += 1;
            } else {
                cards.push(card);
            }
        }
        self.modal = match (cards.is_empty(), skipped, bad) {
            (true, 0, _) => Modal::Message("No contacts in this file.".into()),
            (true, ..) => Modal::Message("They are all here already.".into()),
            _ => Modal::Import { cards, skipped, bad },
        };
    }

    /// Takes what another app handed over until nothing is left or the queue is full (docs/apps/handoff.md). Nothing is
    /// written here. What is fetched waits in `self.handed`, in order, for the system drops items it holds.
    pub(super) fn take_handed(&mut self) {
        while self.handed.has_room() {
            let Ok(item) = handoff::take() else { return };
            if item.mime != incoming::MIME {
                continue;
            }
            let data = match item.content {
                handoff::Content::Data(data) => Ok(data),
                handoff::Content::File(file) => read_handed(file),
            };
            self.handed.push(match data {
                Ok(data) => incoming::read(item.verb == handoff::Verb::Add, &data),
                Err(why) => Incoming::Problem(why),
            });
        }
        // the queue is full: what is left stays with the system, and is asked for again when there is room
        self.handoff_waits = true;
    }

    /// "Write email": hands a new message to the address `index` of the contact to the mail app. The app sends
    /// nothing and the user has the last word in its window, so nothing is asked here.
    pub(super) fn write_email(&mut self, file: &str, index: usize) {
        let Some(contact) = self.store.find(file) else { return };
        let Some(email) = contact.card.emails.get(index) else { return };
        // the menu and the button offer only an address one can write to
        let Some(headers) = outgoing::mail_to(&contact.name, &email.value) else { return };
        let sent = handoff::send(
            handoff::Verb::Add,
            outgoing::MAIL_MIME,
            Some(outgoing::MAIL_APP),
            handoff::Payload::Data(&headers),
        );
        let why = match sent {
            Ok(()) => return,
            Err(handoff::Error::Nothing) => "There is no mail app to write with.",
            Err(handoff::Error::Busy) => "The mail app is busy. Try again in a moment.",
            Err(_) => "Cannot hand this to the mail app now.",
        };
        self.modal = Modal::Message(why.into());
    }

    /// Shows what stands and acts on the answer. Call last in the frame.
    pub(super) fn dialogs(&mut self, ui: &mut Ui) {
        let next = match core::mem::replace(&mut self.modal, Modal::None) {
            Modal::None => Modal::None,
            Modal::Delete(file) => {
                let name = self.store.find(&file).map_or("", |c| &c.name);
                let question = format!("Delete {name}?");
                match ui.dialog_danger(&question, "This cannot be undone.", &["Cancel", "Delete"]) {
                    Some(1) => {
                        self.delete(&file);
                        Modal::None
                    }
                    Some(_) => Modal::None,
                    None => Modal::Delete(file),
                }
            }
            Modal::Discard(next) => match ui.dialog_danger("Discard changes?", "", &["Cancel", "Discard"]) {
                Some(1) => {
                    self.editing = None;
                    ui.blur();
                    self.go(ui, next);
                    return;
                }
                Some(_) => Modal::None,
                None => Modal::Discard(next),
            },
            Modal::PickImport(open) => match pick(ui, open, |ui| chooser::choose_open(ui, FILTER, "")) {
                Picked::Waiting(c) => Modal::PickImport(Some(c)),
                Picked::File(path) => {
                    self.ask_import(&path);
                    return;
                }
                Picked::Nothing => Modal::None,
                Picked::Failed => Modal::Message("Cannot show the file chooser.".into()),
            },
            Modal::Import { cards, skipped, bad } => {
                let s = if cards.len() == 1 { "" } else { "s" };
                let question = format!("Import {} contact{s}?", cards.len());
                let mut message = String::new();
                if skipped > 0 {
                    message = format!("{skipped} already here are skipped.");
                }
                if bad > 0 {
                    message = format!("{message} {bad} cannot be read.");
                }
                match ui.dialog(&question, message.trim(), &["Cancel", "Import"]) {
                    Some(1) => Modal::Importing { cards, done: 0 },
                    Some(_) => Modal::None,
                    None => Modal::Import { cards, skipped, bad },
                }
            }
            Modal::Importing { cards, done } => {
                let end = (done + BATCH).min(cards.len());
                let result = self.store.add(&cards[done..end]);
                let percent = (end * 100 / cards.len().max(1)) as i32;
                let message = format!("{end} of {}", cards.len());
                let cancel = ui.progress_dialog("Importing", &message, percent, "Cancel");
                ui.request_frame();
                match result {
                    Err(e) => Modal::Message(e),
                    Ok(()) if cancel || end == cards.len() => Modal::None,
                    Ok(()) => Modal::Importing { cards, done: end },
                }
            }
            Modal::PickExport { file, chooser: open } => {
                // a suggested name is never made from what is in a card
                let name = if file.is_some() { "contact.vcf" } else { "contacts.vcf" };
                match pick(ui, open, |ui| chooser::choose_save(ui, FILTER, name, "")) {
                    Picked::Waiting(c) => Modal::PickExport { file, chooser: Some(c) },
                    Picked::File(path) => match self.store.export(file.as_deref(), &path) {
                        Ok(()) => Modal::None,
                        Err(e) => Modal::Message(e),
                    },
                    Picked::Nothing => Modal::None,
                    Picked::Failed => Modal::Message("Cannot show the file chooser.".into()),
                }
            }
            Modal::Message(text) => match ui.dialog(&text, "", &["OK"]) {
                Some(_) => Modal::None,
                None => Modal::Message(text),
            },
            Modal::RowMenu(file, x, y) => {
                let email = self.store.find(&file).and_then(|c| c.card.emails.first()).map(|e| e.value.clone());
                // "Write email" is for the first address one can write to; "Copy email" copies the first one
                let writable = self.store.find(&file).and_then(|c| {
                    c.card.emails.iter().position(|e| outgoing::mail_address(&e.value).is_some())
                });
                let write = if writable.is_some() { "Write email" } else { "!Write email" };
                let copy = if email.is_some() { "Copy email" } else { "!Copy email" };
                match ui.popup_menu(x, y, &[write, copy, "Edit", "Export...", "-", "Delete\tDel"]) {
                    Some(choice) => {
                        ui.request_frame();
                        match choice {
                            Some(0) => {
                                self.write_email(&file, writable.unwrap_or(0));
                                core::mem::replace(&mut self.modal, Modal::None)
                            }
                            Some(1) => {
                                if let Some(email) = email {
                                    sys::clipboard_set(&email);
                                }
                                Modal::None
                            }
                            Some(2) => {
                                self.edit_picked();
                                Modal::None
                            }
                            Some(3) => Modal::PickExport { file: Some(file), chooser: None },
                            Some(5) => Modal::Delete(file),
                            _ => Modal::None,
                        }
                    }
                    None => Modal::RowMenu(file, x, y),
                }
            }
            Modal::AddField(x, y) => {
                let Some(editing) = self.editing.as_mut() else { return };
                match ui.popup_menu(x, y, &editing.menu_items()) {
                    Some(choice) => {
                        if let Some(i) = choice {
                            editing.add_field(i);
                            ui.blur();
                        }
                        ui.request_frame();
                        Modal::None
                    }
                    None => Modal::AddField(x, y),
                }
            }
        };
        self.modal = next;
    }
}

/// The content of a handed file, within the limit of an import.
fn read_handed(mut file: fs::File) -> Result<Vec<u8>, &'static str> {
    let mut data = Vec::new();
    let mut block = [0u8; 1024];
    loop {
        match file.read(&mut block) {
            Ok(0) => return Ok(data),
            Ok(n) if data.len() + n > MAX_IMPORT_BYTES => return Err("The file is over 4 MB."),
            Ok(n) => data.extend_from_slice(&block[..n]),
            Err(_) => return Err("The file cannot be read."),
        }
    }
}

enum Picked {
    Waiting(Chooser),
    File(String),
    Nothing,
    Failed,
}

/// One frame of the file chooser: starts it with `start` if it is not open.
fn pick(ui: &mut Ui, open: Option<Chooser>, start: impl FnOnce(&mut Ui) -> process::Result<Chooser>) -> Picked {
    let mut chooser = match open {
        Some(c) => c,
        None => match start(ui) {
            Ok(c) => c,
            Err(_) => {
                ui.request_frame();
                return Picked::Failed;
            }
        },
    };
    match chooser.poll(ui) {
        None => Picked::Waiting(chooser),
        Some(answer) => {
            ui.request_frame();
            match answer {
                Answer::Chosen(choice) => Picked::File(choice.path().into()),
                Answer::Cancelled => Picked::Nothing,
            }
        }
    }
}
