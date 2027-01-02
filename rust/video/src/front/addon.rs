//! The front part's side of the codec add-on (docs/apps/video.md, "The codec add-on"). Before every player it makes the
//! pipes and the picture memory that a decoder would need; when the player says what its film needs, the decoder is
//! started on the other ends and the same player goes on. When the add-on is not installed and the pictures need it,
//! Software is asked for it.

use crate::player::ADDON_FDS;
use crate::raw::{self, Fd};
use alloc::vec::Vec;
use meokit::fs::{File, Mode};
use meokit::process::{Child, Command, Stdio};
use meokit::sys;
use video_core::codec::{CodecId, MEMORY_BYTES};

/// There is an add-on for this processor (docs/packages/codecs.md).
pub const AVAILABLE: bool = cfg!(target_arch = "x86_64");
/// The files without which the add-on is not installed: its version, and the dynamic loader that the decoder names.
/// The loader is looked for here because starting a program without it does not fail: the program ends at once.
const NEEDED: [&str; 2] = ["/data/codecs/ffmpeg63/version", "/data/codecs/ffmpeg63/lib/ld-linux-x86-64.so.2"];
/// The exit status of a program that could not be loaded.
const NOT_LOADED: i32 = 127;

pub fn installed() -> bool {
    AVAILABLE && NEEDED.iter().all(|path| File::open(path, Mode::Read).is_ok())
}

/// Ask Software to install the codecs for a film, and wait for it. True when they are there now.
pub fn install(film: &str) -> bool {
    let done = Command::new("software").arg("--codecs").arg(film).spawn().ok().and_then(|mut c| c.wait().ok());
    done.is_some_and(|status| status.success()) && installed()
}

/// `--check-restriction`: what a restricted decoder could still do, one bit each; `None` without the add-on.
pub fn check() -> Option<i32> {
    if !installed() {
        return None;
    }
    let memory = raw::memory(MEMORY_BYTES)?;
    let mut command = helper("check");
    command.pass(3, &memory.file);
    command.spawn().ok()?.wait().ok()?.code()
}

/// The decoder program with the four rights taken: what the kernel asks of a program that may load the libraries
/// (docs/security/sandbox-design.md, "The codec folder").
fn helper(argument: &str) -> Command {
    let mut command = Command::new("video-decoder");
    command.arg(argument);
    command.no_files().no_network().no_windows().no_spawn();
    command
}

/// The player's ends, in the order of `ADDON_FDS`. They are closed here once the player has them.
pub struct PlayerEnds([Fd; 5]);

impl PlayerEnds {
    pub fn pass(&self, command: &mut Command) {
        for (number, file) in ADDON_FDS.into_iter().zip(&self.0) {
            command.pass(number, &file.file);
        }
    }
}

/// The ends that are kept for the decoders: each pair until its decoder is started or not wanted. While this side
/// holds them the player cannot tell that no decoder is there, so they are dropped as soon as it is known.
#[derive(Default)]
pub struct Decoders {
    /// Standard input, standard output and the picture memory.
    picture: Option<(Fd, Fd, Fd)>,
    /// The decoder of pictures, among `running`.
    picture_child: Option<usize>,
    sound: Option<(Fd, Fd)>,
    running: Vec<Child>,
}

impl Decoders {
    /// The pipes and the memory for one player. `None` where there is no add-on, or for lack of memory.
    pub fn new() -> Option<(PlayerEnds, Decoders)> {
        if !AVAILABLE {
            return None;
        }
        let (picture_in, to_picture) = raw::pipe()?;
        let (from_picture, picture_out) = raw::pipe()?;
        let (sound_in, to_sound) = raw::pipe()?;
        let (from_sound, sound_out) = raw::pipe()?;
        // one memory, mapped by the player to read and by the decoder to write
        let memory = raw::memory(MEMORY_BYTES)?;
        let theirs = raw::duplicate(&memory)?;
        let ours = Decoders {
            picture: Some((picture_in, picture_out, memory)),
            picture_child: None,
            sound: Some((sound_in, sound_out)),
            running: Vec::new(),
        };
        Some((PlayerEnds([to_picture, from_picture, theirs, to_sound, from_sound]), ours))
    }

    /// Start the decoder of pictures. False when it cannot be run.
    pub fn start_picture(&mut self, codec: CodecId) -> bool {
        let Some((input, output, memory)) = self.picture.take() else { return false };
        let started = codec.is_picture() && self.start(codec, input, output, Some(&memory));
        if started {
            self.picture_child = Some(self.running.len() - 1);
        }
        started
    }

    /// Whether the decoder of pictures ended because it could not be loaded: the add-on is there and cannot be used.
    /// Asked once its player has given up on it, so it is ending or has ended.
    pub fn picture_not_loaded(&mut self) -> bool {
        let Some(child) = self.picture_child.and_then(|i| self.running.get_mut(i)) else { return false };
        for _ in 0..100 {
            match child.try_wait() {
                Ok(Some(status)) => return status.code() == Some(NOT_LOADED),
                Ok(None) => sys::sleep_ms(10),
                Err(_) => break,
            }
        }
        false
    }

    /// Start the decoder of sound, or with `wanted` false only close its ends: the film then plays without.
    pub fn start_sound(&mut self, wanted: bool) {
        if let Some((input, output)) = self.sound.take() {
            if wanted {
                self.start(CodecId::Aac, input, output, None);
            }
        }
    }

    /// The player is ready: it asks for nothing more.
    pub fn close(&mut self) {
        self.picture = None;
        self.sound = None;
    }

    fn start(&mut self, codec: CodecId, input: Fd, output: Fd, memory: Option<&Fd>) -> bool {
        let number = [b'0' + codec as u8];
        let mut command = helper(core::str::from_utf8(&number).unwrap_or_default());
        command.stdin(Stdio::File(input.file)).stdout(Stdio::File(output.file)).stderr(Stdio::Null);
        if let Some(memory) = memory {
            command.pass(3, &memory.file);
        }
        // a loader that is missing or refused shows later, as the status NOT_LOADED
        command.spawn().map(|child| self.running.push(child)).is_ok()
    }
}

impl Drop for Decoders {
    /// A decoder ends by itself when its player is gone; one that does not is ended here.
    fn drop(&mut self) {
        for child in &mut self.running {
            let _ = child.try_wait();
            let _ = child.kill();
            let _ = child.wait();
        }
    }
}
