// Host test wrapper for the pure parts of c3ui: text editing model and focus traversal (run by tools/test-input.sh).
extern crate alloc;
#[path = "../sdk/rust/meokit/src/textmodel.rs"]
mod textmodel;
#[path = "../sdk/rust/meokit/src/editlink.rs"]
mod editlink;
#[path = "../sdk/rust/meokit/src/focus.rs"]
mod focus;
#[path = "../sdk/rust/meokit/src/intake.rs"]
mod intake;
#[path = "../sdk/rust/meokit/src/scrollmodel.rs"]
mod scrollmodel;
#[path = "../sdk/rust/meokit/src/layoutmodel.rs"]
mod layoutmodel;
#[path = "../sdk/rust/meokit/src/repaint.rs"]
mod repaint;
#[path = "../sdk/rust/meokit/src/menumodel.rs"]
mod menumodel;
