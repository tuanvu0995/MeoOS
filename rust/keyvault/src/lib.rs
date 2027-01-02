//! KeyApp vault: the encrypted file format, key slots, items and the password generator.
//! See docs/security/keyapp-design.md. No cryptography is implemented here: `mono` wraps Monocypher.
#![cfg_attr(not(test), no_std)]

extern crate alloc;

mod gen;
pub mod mono;
mod vault;

pub use gen::{generate_password, Charset};
pub use mono::Secret;
pub use vault::{Error, Item, ItemData, KdfParams, Kind, Rng, Vault, MAX_FIELD, MAX_ITEMS, MAX_SECRET};

#[cfg(test)]
mod tests;
