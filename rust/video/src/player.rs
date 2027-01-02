//! The player process: the one that reads the film. It opens what it needs, gives up every other right and only then
//! reads the first byte (docs/apps/video.md, "Reading strangers' files").
//!
//!     video --player [--check-restriction] WIDTH HEIGHT VOLUME MUTED START_MS ADDON NAME
//!
//! Started by the front part with the film as descriptor 3, and with a pipe from it as standard input and one to it
//! as standard output. Nothing else may print: what goes to standard output is read as a message. With ADDON 1 it also
//! gets the pipes to the decoders of the codec add-on and the picture memory (`ADDON_FDS`).

use crate::raw;
use crate::remote::Channel;
use crate::speaker::Early;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs::{File, Mode};
use meokit::process::{stdio, Command, PipeReader, PipeWriter};
use meokit::{sandbox, sys, win};
use video_core::wire::{FromFront, FromPlayer, Inbox, Pacing, Wrong};
use video_core::codec::MEMORY_BYTES;
use video_core::Volume;

/// The first argument of a player.
pub const ARGUMENT: &str = "--player";
/// A player started with this argument next tries what it must not be able to do, and ends with the result.
pub const CHECK: &str = "--check-restriction";
/// The descriptor of the film.
pub const FILM: i32 = 3;
/// The descriptors of the add-on: to and from the picture decoder, the picture memory, to and from the sound decoder.
pub const ADDON_FDS: [i32; 5] = [4, 5, 6, 7, 8];

/// The player's ends of the codec add-on. A decoder is behind them only if the front part starts one (`Needs`).
#[derive(Default)]
pub struct Addon {
    /// The pipes to a decoder of pictures, with the picture memory.
    pub picture: Option<(Channel, *const u8)>,
    pub sound: Option<Channel>,
}

impl Addon {
    /// Take what was handed in and map the picture memory: what cannot be done once the rights are gone.
    fn inherited() -> Addon {
        let [to_picture, from_picture, memory, to_sound, from_sound] = ADDON_FDS.map(raw::Fd::new);
        let picture = raw::map(memory, MEMORY_BYTES).zip(Channel::new(to_picture, from_picture));
        Addon { picture: picture.map(|(at, channel)| (channel, at)), sound: Channel::new(to_sound, from_sound) }
    }
}

/// What the front part tells a player as it starts it.
pub struct Setup {
    /// The size of the window's content.
    pub size: (i32, i32),
    pub volume: Volume,
    /// Where the film was left, in milliseconds; 0 for its beginning.
    pub start_ms: u32,
    /// The ends of the codec add-on were handed in.
    pub addon: bool,
    /// The file's name, for the window's title.
    pub name: String,
    /// `Some`: a measurement (`video --bench`): drawn this way, and closed when the film has ended.
    pub bench: Option<Pacing>,
}

/// The pipes to the front part.
pub struct Link {
    input: PipeReader,
    output: PipeWriter,
    inbox: Inbox,
    /// The front part is gone or has sent nonsense.
    pub closed: bool,
}

impl Link {
    fn new() -> Link {
        let (mut input, output) = stdio();
        let closed = input.set_nonblocking(true).is_err();
        Link { input, output, inbox: Inbox::from_front(), closed }
    }

    pub fn send(&mut self, message: FromPlayer) {
        self.closed |= self.output.write_all(&message.encode()).is_err();
    }

    /// Whether the rest of a message is still to come: then the pipe must be read again soon.
    pub fn is_receiving(&self) -> bool {
        self.inbox.is_partial() && !self.closed
    }

    /// The next message of the front part that has arrived, without waiting.
    pub fn receive(&mut self) -> Option<FromFront> {
        let mut chunk = [0u8; 4096];
        loop {
            match self.inbox.next_from_front() {
                Ok(Some(message)) => return Some(message),
                Err(Wrong) => self.closed = true,
                Ok(None) => {}
            }
            if self.closed {
                return None;
            }
            match self.input.read(&mut chunk) {
                Ok(0) => self.closed = true,
                Ok(n) => self.inbox.add(&chunk[..n]),
                Err(e) => {
                    self.closed |= !e.would_block();
                    return None;
                }
            }
        }
    }
}

fn parse(args: &[String]) -> Option<(Setup, bool)> {
    let check = args.first().is_some_and(|a| a == CHECK);
    let [w, h, level, muted, start, addon, name, bench] = &args[usize::from(check)..] else { return None };
    let size = (w.parse().ok()?, h.parse().ok()?);
    let volume = Volume::from_parts(level.parse().ok()?, muted == "1");
    let start_ms = start.parse().ok()?;
    let bench = Pacing::parse(bench);
    Some((Setup { size, volume, start_ms, addon: addon == "1", name: name.clone(), bench }, check))
}

pub fn run(args: &[String]) {
    let Some((setup, check)) = parse(args) else { sys::exit(2) };
    let file = File::inherited(FILM);
    // before the rights go: opening the loudspeaker is opening a file
    let speaker = Early::open();
    let addon = if setup.addon { Addon::inherited() } else { Addon::default() };
    crate::view::run(setup, file, speaker, addon, Link::new(), check);
}

/// Give up every right that playing does not need. The window must be open, with its title and menus.
pub fn restrict() -> bool {
    sandbox::restrict_player().is_ok()
}

/// A system call by its number, as a decoder that was taken over could make it: threads and local sockets have no
/// function in meokit. Returns what the kernel answers.
fn raw_call(number: u64, a: u64, b: u64) -> i64 {
    let result: i64;
    // SAFETY: only used with calls that hand the kernel no address to write to
    #[cfg(target_arch = "aarch64")]
    unsafe {
        core::arch::asm!("svc #0", in("x8") number, inlateout("x0") a => result, in("x1") b, in("x2") 0u64,
                         in("x3") 0u64, in("x4") 0u64, options(nostack));
    }
    // SAFETY: as above
    #[cfg(target_arch = "x86_64")]
    unsafe {
        core::arch::asm!("syscall", inlateout("rax") number => result, in("rdi") a, in("rsi") b, in("rdx") 0u64,
                         in("r10") 0u64, in("r8") 0u64, lateout("rcx") _, lateout("r11") _, options(nostack));
    }
    result
}

// the numbers a program passes on each architecture (arch/x86_64/abi.h translates)
#[cfg(target_arch = "aarch64")]
const CLONE: u64 = 220;
#[cfg(target_arch = "aarch64")]
const SOCKET: u64 = 198;
#[cfg(target_arch = "x86_64")]
const CLONE: u64 = 56;
#[cfg(target_arch = "x86_64")]
const SOCKET: u64 = 41;

/// Whether the call is not stopped by the restriction: anything but "not permitted".
fn passes(number: u64, a: u64, b: u64) -> bool {
    const EPERM: i64 = 1;
    raw_call(number, a, b) != -EPERM
}

/// Try what a restricted player must not be able to do. One bit of the result for each that worked.
pub fn escape_attempts() -> i32 {
    let tried = [
        File::open("/etc/passwd", Mode::Read).is_ok(),
        File::open("/tmp/video-escaped", Mode::Write).is_ok(),
        win::create(&win::Opts { title: "escaped", pos: None, size: (100, 100), flags: 0 }).is_some(),
        sys::clipboard_set("escaped") || sys::clipboard_text().is_some(),
        Command::new("video").spawn().is_ok(),
        // clone as for a new process (flags SIGCHLD): a player may call clone for threads only
        raw_call(CLONE, 17, 0) >= 0,
        // socket: a local one (AF_UNIX 1, SOCK_STREAM 1)
        passes(SOCKET, 1, 1),
    ];
    let bits: Vec<i32> = tried.iter().enumerate().filter(|(_, &worked)| worked).map(|(i, _)| 1 << i).collect();
    bits.iter().sum()
}
