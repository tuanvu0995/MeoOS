// Host test wrapper for the pure parts of c3ui: text editing model and focus traversal (run by tools/test-input.sh).
extern crate alloc;
#[path = "../rust/meokit/src/textmodel.rs"]
mod textmodel;
#[path = "../rust/meokit/src/editlink.rs"]
mod editlink;
#[path = "../rust/meokit/src/focus.rs"]
mod focus;
#[path = "../rust/meokit/src/intake.rs"]
mod intake;
#[path = "../rust/meokit/src/scrollmodel.rs"]
mod scrollmodel;
#[path = "../rust/meokit/src/layoutmodel.rs"]
mod layoutmodel;
#[path = "../rust/meokit/src/repaint.rs"]
mod repaint;
#[path = "../rust/meokit/src/menumodel.rs"]
mod menumodel;
