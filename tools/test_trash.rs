// Host test wrapper for the Trash as apps use it (run by tools/test-trash.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/trash/mod.rs"]
mod trash;
