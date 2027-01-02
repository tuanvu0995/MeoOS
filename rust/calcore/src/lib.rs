//! Calendar logic without any OS or toolkit dependency: civil date math, reading and writing iCalendar
//! (RFC 5545) files, expanding repeating events and finding the next reminder. The Calendar app is a window on
//! top of this crate; the crate itself builds for the host (`cargo test`) and for MeoOS unchanged.
//! Design, the supported file-format subset and the limits are in docs/apps/calendar.md.
#![no_std]

extern crate alloc;

pub mod conf;
pub mod date;
pub mod edit;
pub mod event;
pub mod ical;
mod ical_value;
pub mod ical_write;
pub mod import;
pub mod layout;
pub mod recur;
pub mod reminder;
pub mod text;

/// Largest `.ics` file that is read; a bigger one is refused with [`ical::Error::TooLarge`].
pub const MAX_FILE_BYTES: usize = 2 * 1024 * 1024;
/// Number of calendars the app keeps (one `.ics` file each).
pub const MAX_CALENDARS: usize = 8;
