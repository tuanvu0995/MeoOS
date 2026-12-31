//! The tiles of the list and duplicates. Pure. Order and search are the `vcard` crate's, shared with other programs.

use alloc::string::String;
use vcard::{phone_key, sort_key, Card};

/// Colours of an initial's tile; which one a name gets.
pub const TILE_COLORS: usize = 6;

/// The letter in an initial's tile.
pub fn initial(name: &str) -> String {
    name.chars().next().map(|c| c.to_uppercase().collect()).unwrap_or_default()
}

/// The same name always has the same tile colour.
pub fn tile_color(name: &str) -> usize {
    name.bytes().fold(0u32, |h, b| h.wrapping_mul(31).wrapping_add(u32::from(b))) as usize % TILE_COLORS
}

/// Is `new` already there as `old`? The same `UID`; else the same name and a shared email or phone, or neither
/// has any and the company is the same.
pub fn duplicate(old: &Card, new: &Card) -> bool {
    if let (Some(a), Some(b)) = (old.uid(), new.uid()) {
        if a == b {
            return true;
        }
    }
    if sort_key(&old.display_name()) != sort_key(&new.display_name()) {
        return false;
    }
    let none = |c: &Card| c.emails.is_empty() && c.phones.is_empty();
    if none(old) || none(new) {
        return none(old) && none(new) && sort_key(&old.company) == sort_key(&new.company);
    }
    old.emails.iter().any(|a| new.emails.iter().any(|b| a.value.eq_ignore_ascii_case(&b.value)))
        || old.phones.iter().any(|a| new.phones.iter().any(|b| phone_key(&a.value) == phone_key(&b.value)))
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec::Vec;
    use vcard::Typed;

    fn card(first: &str, email: &str) -> Card {
        let emails = if email.is_empty() { Vec::new() } else { Vec::from([Typed { value: email.into(), ..Typed::default() }]) };
        Card { first: first.into(), emails, ..Card::default() }
    }

    #[test]
    fn duplicates() {
        assert!(duplicate(&card("Ada", "a@b.c"), &card("ada", "A@B.C")));
        assert!(!duplicate(&card("Ada", "a@b.c"), &card("Ada", "d@e.f")));
        assert!(!duplicate(&card("Ada", "a@b.c"), &card("Ada", "")));
        assert!(duplicate(&card("Ada", ""), &card("Ada", "")));
    }
}
