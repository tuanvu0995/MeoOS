//! The player process and the pipes to it. What it says is not trusted: anything that is not a message ends it.

use crate::player::{ARGUMENT, CHECK, FILM};
use alloc::format;
use alloc::string::ToString;
use meokit::fs::{self, File};
use meokit::process::{Command, Stdio};
use video_core::wire::{FromFront, FromPlayer, Inbox, Pacing, Wrong};
use video_core::Volume;

use super::addon::{Decoders, PlayerEnds};
use super::files::Source;

pub struct Child {
    process: meokit::process::Child,
    inbox: Inbox,
    pub source: Source,
    /// The ends of the codec add-on and its decoders, which live as long as the player.
    pub decoders: Decoders,
}

fn command(film: &File, size: (i32, i32), volume: Volume, start_ms: u32, name: &str, check: bool,
           addon: Option<&PlayerEnds>, bench: Option<Pacing>) -> Command {
    let (level, muted) = volume.parts();
    let mut command = Command::new("video");
    command.arg(ARGUMENT);
    if check {
        command.arg(CHECK);
    }
    command.args([size.0.to_string(), size.1.to_string(), level.to_string(), u8::from(muted).to_string()]);
    command.arg(&start_ms.to_string());
    command.arg(if addon.is_some() { "1" } else { "0" });
    if let Some(ends) = addon {
        ends.pass(&mut command);
    }
    command.arg(name).arg(bench.map_or("-", Pacing::name)).pass(FILM, film).stdin(Stdio::Piped).stdout(Stdio::Piped);
    command
}

impl Child {
    /// Start a player for an open film, with a window of this size, from `start_ms` on. `source` is the file as it
    /// is now, under which its position is remembered.
    pub fn spawn(film: &File, size: (i32, i32), volume: Volume, start_ms: u32, source: Source,
                 bench: Option<Pacing>) -> Option<Child> {
        let (ends, decoders) = Decoders::new().map_or_else(|| (None, Decoders::default()), |(e, d)| (Some(e), d));
        let name = fs::file_name(&source.path);
        let process = command(film, size, volume, start_ms, name, false, ends.as_ref(), bench).spawn().ok()?;
        Some(Child { process, inbox: Inbox::from_player(), source, decoders })
    }

    pub fn send(&mut self, message: &FromFront) {
        // a player that is gone shows when its pipe is read
        if let (Some(input), Some(bytes)) = (self.process.stdin.as_mut(), message.encode()) {
            let _ = input.write_all(&bytes);
        }
    }

    /// The next message, waiting for it. `None` when the player has ended, or after it sent something wrong.
    pub fn receive(&mut self) -> Option<FromPlayer> {
        let mut chunk = [0u8; 256];
        loop {
            match self.inbox.next_from_player() {
                Ok(Some(message)) => return Some(message),
                Ok(None) => {}
                Err(Wrong) => {
                    let _ = self.process.kill();
                    return None;
                }
            }
            match self.process.stdout.as_mut()?.read(&mut chunk) {
                Ok(0) | Err(_) => return None,
                Ok(n) => self.inbox.add(&chunk[..n]),
            }
        }
    }
}

impl Drop for Child {
    fn drop(&mut self) {
        // one that has not ended by itself is ended here (nothing for one that was collected); the wait collects it
        let _ = self.process.try_wait();
        let _ = self.process.kill();
        let _ = self.process.wait();
    }
}

/// `--check-restriction`: start a player that tries what it must not be able to do, and say what came of it.
pub fn check(path: &str, volume: Volume) {
    let result = File::open(path, meokit::fs::Mode::Read).ok().and_then(|film| {
        let mut player = command(&film, (320, 180), volume, 0, "check", true, None, None).spawn().ok()?;
        player.wait().ok()?.code()
    });
    let text = result.map_or_else(|| "no answer".to_string(), |bits| format!("{bits:#x}"));
    meokit::println!("video: what a restricted player could still do: {text}");
    if let Some(bits) = super::addon::check() {
        meokit::println!("video: what a restricted decoder could still do: {bits:#x}");
    }
}
