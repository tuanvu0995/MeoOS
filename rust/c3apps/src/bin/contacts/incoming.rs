//! What to do with a vCard that another app handed over (docs/apps/handoff.md). Pure; the bytes are untrusted.

use alloc::boxed::Box;
use alloc::collections::VecDeque;
use alloc::vec::Vec;
use vcard::Card;

/// The only type the app takes, as `package.conf` declares it.
pub const MIME: &str = "text/vcard";

const NO_CONTACTS: &str = "No contacts in this card.";

/// What the app does with a handed item. None of it is written without a further press of the user.
#[derive(Clone)]
pub enum Incoming {
    /// Fill the form of a new contact, for the user to save.
    New(Box<Card>),
    /// Ask the import question; `bad` cards of the data cannot be read.
    Import { cards: Vec<Card>, bad: usize },
    /// Say why there is nothing to take.
    Problem(&'static str),
}

/// The most items kept here. The system holds one more for the app and says "busy" to senders after that; an item
/// it holds is dropped after 60 s (docs/apps/handoff.md), so what has been fetched is kept here, in order.
pub const MAX_WAITING: usize = 8;

/// Items fetched from the system that have not been shown yet, oldest first.
#[derive(Default)]
pub struct Waiting(VecDeque<Incoming>);

impl Waiting {
    pub fn has_room(&self) -> bool {
        self.0.len() < MAX_WAITING
    }
    pub fn is_empty(&self) -> bool {
        self.0.is_empty()
    }
    /// A newly fetched item goes last.
    pub fn push(&mut self, item: Incoming) {
        self.0.push_back(item);
    }
    /// An item whose question was cut short goes first again, so that it is not lost and keeps its turn.
    pub fn put_back(&mut self, item: Incoming) {
        self.0.push_front(item);
    }
    pub fn next(&mut self) -> Option<Incoming> {
        self.0.pop_front()
    }
}

/// Reads `data` for the verb "add" (`add`) or "open". "add" of exactly one card fills the form; several cards do
/// not fit one form and are asked about as an import.
pub fn read(add: bool, data: &[u8]) -> Incoming {
    let mut parsed = vcard::parse(data);
    match parsed.cards.pop() {
        None => Incoming::Problem(NO_CONTACTS),
        Some(card) if add && parsed.cards.is_empty() && parsed.bad == 0 => Incoming::New(Box::new(card)),
        Some(card) => {
            parsed.cards.push(card);
            Incoming::Import { cards: parsed.cards, bad: parsed.bad }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const ADA: &str = "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Ada Byron\r\nEND:VCARD\r\n";

    #[test]
    fn one_card_to_add_fills_the_form() {
        assert!(matches!(read(true, ADA.as_bytes()), Incoming::New(c) if c.first == "Ada" && c.last == "Byron"));
    }

    #[test]
    fn open_and_more_than_one_card_are_asked_about() {
        assert!(matches!(read(false, ADA.as_bytes()), Incoming::Import { cards, bad: 0 } if cards.len() == 1));
        let two = [ADA, ADA].concat();
        assert!(matches!(read(true, two.as_bytes()), Incoming::Import { cards, bad: 0 } if cards.len() == 2));
        let cut = [ADA, "BEGIN:VCARD\r\n"].concat();
        assert!(matches!(read(true, cut.as_bytes()), Incoming::Import { cards, bad: 1 } if cards.len() == 1));
    }

    #[test]
    fn data_without_a_card_is_refused() {
        for data in [&b""[..], b"\xff\xfe\x00", b"BEGIN:VCARD\r\nVERSION:3.0\r\n"] {
            assert!(matches!(read(true, data), Incoming::Problem(_)));
        }
    }

    #[test]
    fn items_wait_in_order_and_a_cut_short_one_keeps_its_turn() {
        let card = |n: &str| read(true, format!("BEGIN:VCARD\r\nVERSION:4.0\r\nFN:{n}\r\nEND:VCARD\r\n").as_bytes());
        let name = |i: Incoming| match i {
            Incoming::New(c) => c.full.clone(),
            _ => String::new(),
        };
        let mut w = Waiting::default();
        w.push(card("A"));
        let a = w.next().unwrap(); // A is on screen with "Discard changes?"
        w.push(card("B")); // B arrives meanwhile
        w.put_back(a); // the window is asked to close: the question changes, A goes back
        assert_eq!(name(w.next().unwrap()), "A");
        assert_eq!(name(w.next().unwrap()), "B");
        assert!(w.next().is_none());
        for _ in 0..MAX_WAITING {
            w.push(card("C"));
        }
        assert!(!w.has_room());
    }
}
