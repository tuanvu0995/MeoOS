// Host test wrapper for the parts of Notes and Sticky Notes that draw nothing (run by tools/test-notes.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/notestore/mod.rs"]
mod notestore;
#[path = "../rust/c3apps/src/notestate/mod.rs"]
mod notestate;
#[path = "../rust/c3apps/src/loginitems/mod.rs"]
mod loginitems;
