// Host test wrapper for Clock's pure logic (rust/c3apps/src/clock). Run by tools/clock-test.sh: the modules
// carry their own `#[cfg(test)]` tests; this file only gives them a crate to live in.
extern crate alloc;

#[path = "../../rust/c3apps/src/clock/mod.rs"]
mod clock;
