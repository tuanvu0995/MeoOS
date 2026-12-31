// Host test wrapper for the pure part of the Terminal: its screen model and parser (run by tools/test-terminal.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/apps/terminal_vt.rs"]
mod terminal_vt;

/// What the screen model uses of the kernel bindings: the width table, which is C (lib/utf8.c) and is
/// linked into the test as it is into the system.
mod sys {
    extern "C" {
        fn utf8_width(cp: u32) -> i32;
    }
    pub fn char_columns(cp: u32) -> usize {
        unsafe { utf8_width(cp) }.clamp(0, 2) as usize
    }
}
