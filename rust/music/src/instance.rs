//! One player per user. A window can be closed while its music goes on, and a new start of the app must not
//! start a second player or cut the sound: it asks the running one to show its window, and ends.
//!
//! `<data>/running` exists while a player does; `<data>/show` asks it for its window, and holds the path of the
//! file to play, or nothing. The player takes it away when it has seen it. A request that nobody takes means the
//! player is gone.
//!
//! **Planned:** use the display server's "one instance per app" for the case that a window is open.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

use meokit::{fs, sys};

/// How often a player looks for a request.
pub const CHECK_MS: u32 = 500;
/// How long a new start waits for the running player to answer.
const ANSWER_MS: u32 = 2000;
/// The longest request that is read: more than any path of the system.
const MAX_REQUEST: usize = 512;

/// What a new start asked of the running player, besides its window.
pub struct Request {
    /// The absolute path of the file to play.
    pub file: Option<String>,
}

pub struct Instance {
    running: String,
    show: String,
    looked_at: u32,
}

impl Instance {
    /// `None` when a player runs already: it has been asked to show itself, and to play `file` if one is given,
    /// and this process is done.
    pub fn start(data: &str, file: Option<&str>) -> Option<Instance> {
        let running = format!("{data}/running");
        let show = format!("{data}/show");
        if fs::exists(&running) {
            ask(&show, file.unwrap_or(""));
            let begun = sys::now_ms();
            while sys::now_ms().wrapping_sub(begun) < ANSWER_MS {
                sys::sleep_ms(50);
                if !fs::exists(&show) {
                    return None;
                }
            }
        }
        let _ = fs::remove(&show);
        let _ = fs::File::open_no_follow(&running, fs::Mode::Write);
        Some(Instance { running, show, looked_at: 0 })
    }

    /// Was the window asked for since the last call?
    pub fn asked(&mut self) -> Option<Request> {
        if sys::now_ms().wrapping_sub(self.looked_at) < CHECK_MS {
            return None;
        }
        self.looked_at = sys::now_ms();
        // taken by renaming first: a request that comes while this one is read is kept for the next look
        let taken = format!("{}.taken", self.show);
        fs::rename(&self.show, &taken).ok()?;
        let path = read(&taken);
        let _ = fs::remove(&taken);
        Some(Request { file: path.filter(|p| p.starts_with('/')) })
    }

    pub fn leave(&self) {
        let _ = fs::remove(&self.running);
    }
}

/// Writes the request under a name of its own and renames it into place, so that the player never reads half of
/// one. Neither step writes through a link.
fn ask(show: &str, file: &str) {
    let tag = meokit::random::bytes::<4>().map_or_else(sys::now_ms, u32::from_le_bytes);
    let temporary = format!("{show}.{tag:08x}");
    let written = fs::File::create_new(&temporary).and_then(|mut f| f.write_all(file.as_bytes()));
    if written.is_err() || fs::rename(&temporary, show).is_err() {
        let _ = fs::remove(&temporary);
    }
}

fn read(path: &str) -> Option<String> {
    let mut file = fs::File::open_no_follow(path, fs::Mode::Read).ok()?;
    let mut data = Vec::new();
    let mut buf = [0u8; 128];
    while data.len() <= MAX_REQUEST {
        match file.read(&mut buf).ok()? {
            0 => return String::from_utf8(data).ok(),
            n => data.extend_from_slice(&buf[..n]),
        }
    }
    None
}
