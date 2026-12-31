// Host test wrapper for the Voice Recorder's logic (rust/c3apps/src/recorder.rs), run by tools/audio-test.sh.
extern crate alloc;
#[path = "../rust/c3apps/src/wav.rs"]
mod wav;
#[path = "../rust/c3apps/src/recorder.rs"]
mod recorder;
