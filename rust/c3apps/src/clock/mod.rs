//! The parts of Clock that do not touch the screen or the system: time arithmetic and text, stopwatch and
//! timer state, alarm rules, the data file. Host test: `tools/clock-test.sh`. The window is `apps/clock/`.

pub mod alarms;
pub mod mark;
pub mod search;
pub mod stopwatch;
pub mod store;
pub mod timefmt;
pub mod timer;
