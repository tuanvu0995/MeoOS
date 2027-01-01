//! The sound side of Voice Recorder, in a thread of its own: it reads the microphone into a file and plays a
//! file back, also while the window is minimised, covered or being dragged. The window sends commands and reads
//! a [`Status`]; nothing else is shared. The rules (when to write the header, when to stop) are in
//! `c3apps::recorder`.

use alloc::string::String;
use alloc::sync::Arc;
use alloc::vec;
use alloc::vec::Vec;
use core::cell::Cell;
use c3apps::audio::{self, Format, Player, Recorder};
use c3apps::recorder::{Playback, Session, Stop};
use c3apps::wav;
use meokit::fs::{self, File, Mode, Seek};
use meokit::sync::{Condvar, Mutex};
use meokit::{sys, thread};

/// Points of the level history and of a recording's picture.
pub const BARS: usize = 48;
/// One point of the level history.
const BAR_MS: u32 = 100;
const TICK_MS: u32 = 10;
const CHUNK: usize = 4096;

pub enum Command {
    /// Create `path` and record into it.
    Record { path: String, folder: String },
    /// Pause or go on, whatever is running.
    Pause(bool),
    /// End the recording or the playing.
    Stop,
    Play { path: String, file: String, from_ms: u64 },
    Seek(u64),
    Quit,
}

#[derive(Clone, Default)]
pub enum Phase {
    #[default]
    Idle,
    Recording { paused: bool, ms: u64, bytes: u64, levels: Vec<u8> },
    Playing { file: String, paused: bool, ms: u64 },
}

#[derive(Clone, Default)]
pub struct Status {
    pub phase: Phase,
    /// Why the last command failed or a recording ended by itself; cleared by the next command.
    pub error: Option<&'static str>,
    /// Counts the recordings saved: when it changes the window reads the folder again.
    pub saved: u32,
    /// Where the last playing stopped: 0 after it reached the end.
    pub left_at_ms: u64,
    /// Commands carried out so far.
    done: u32,
}

struct Shared {
    queue: Mutex<Vec<Command>>,
    wake: Condvar,
    status: Mutex<Status>,
}

pub struct Engine {
    shared: Arc<Shared>,
    thread: Option<thread::JoinHandle>,
    sent: Cell<u32>,
}

impl Engine {
    pub fn start() -> Engine {
        let shared = Arc::new(Shared { queue: Mutex::new(Vec::new()), wake: Condvar::new(), status: Mutex::new(Status::default()) });
        let theirs = shared.clone();
        let thread = thread::spawn(move || run(&theirs)).ok();
        if thread.is_none() {
            shared.status.lock().error = Some("Cannot start the sound thread");
        }
        Engine { shared, thread, sent: Cell::new(0) }
    }

    pub fn send(&self, command: Command) {
        self.sent.set(self.sent.get().wrapping_add(1));
        self.shared.queue.lock().push(command);
        self.shared.wake.notify_one();
    }

    /// Is a command still on its way, so that [`Engine::status`] does not show it yet?
    pub fn pending(&self) -> bool {
        self.thread.is_some() && self.shared.status.lock().done != self.sent.get()
    }

    pub fn status(&self) -> Status {
        self.shared.status.lock().clone()
    }
}

impl Drop for Engine {
    /// Ends a recording (its file is complete afterwards) and waits for the thread.
    fn drop(&mut self) {
        self.send(Command::Quit);
        self.thread.take();
    }
}

struct Taking {
    mic: Recorder,
    file: File,
    folder: String,
    session: Session,
    free: u64,
    free_at: u32,
    bytes: u64,
    levels: Vec<u8>,
    peak: u8,
    peak_at: u32,
}

struct Playing {
    player: Player,
    file: File,
    name: String,
    at: Playback,
    channels: u8,
    paused: bool,
}

impl Playing {
    /// The position the listener hears.
    fn heard_ms(&self) -> u64 {
        let pending = self.player.position().map_or(0, |p| p.queued as u64);
        self.at.position_ms().saturating_sub(pending * 1000 / self.player.format().rate as u64)
    }
}

enum Job {
    None,
    Taking(Taking),
    Playing(Playing),
}

fn message(e: audio::Error, recording: bool) -> &'static str {
    match e {
        audio::Error::NoDevice if recording => "No microphone",
        audio::Error::NoDevice => "No sound output",
        audio::Error::Busy => "Sound device busy",
        audio::Error::Denied => "Microphone not allowed",
        _ if recording => "Recording failed",
        _ => "Playing failed",
    }
}

fn begin_recording(path: &str, folder: String) -> Result<Taking, &'static str> {
    let mic = Recorder::open(1).map_err(|e| message(e, true))?;
    mic.set_nonblocking(true).map_err(|e| message(e, true))?;
    let session = Session::new(wav::Spec::RECORDING, sys::now_ms() as u64);
    let mut file = File::create_new(path).map_err(|_| "Cannot create the file")?;
    file.write_all(&session.header()).map_err(|_| "Cannot write the file")?;
    let now = sys::now_ms();
    Ok(Taking { mic, file, folder, session, free: u64::MAX, free_at: now.wrapping_sub(1000), bytes: wav::HEADER_LEN as u64, levels: Vec::new(), peak: 0, peak_at: now })
}

impl Taking {
    /// Move what the microphone has into the file. An error ends the recording.
    fn pump(&mut self) -> Result<(), &'static str> {
        let mut samples = [0i16; CHUNK / 2];
        let mut bytes = [0u8; CHUNK];
        loop {
            let now = sys::now_ms();
            if now.wrapping_sub(self.free_at) >= 1000 {
                self.free_at = now;
                self.free = fs::disk_usage_at(&self.folder).map_or(u64::MAX, |(total, used)| total.saturating_sub(used));
            }
            let n = match self.mic.read(&mut samples) {
                Ok(0) | Err(audio::Error::WouldBlock) => return Ok(()),
                Ok(n) => n,
                Err(e) => return Err(message(e, true)),
            };
            self.peak = self.peak.max(audio::level(&samples[..n]));
            if now.wrapping_sub(self.peak_at) >= BAR_MS {
                if self.levels.len() == BARS {
                    self.levels.remove(0);
                }
                self.levels.push(self.peak);
                (self.peak, self.peak_at) = (0, now);
            }
            for (i, s) in samples[..n].iter().enumerate() {
                bytes[2 * i..2 * i + 2].copy_from_slice(&s.to_le_bytes());
            }
            let step = self.session.step(2 * n, now as u64, self.free);
            self.file.write_all(&bytes[..step.append]).map_err(|_| "Cannot write the file")?;
            self.bytes += step.append as u64;
            if step.write_header {
                self.write_header().map_err(|_| "Cannot write the file")?;
            }
            match step.stop {
                Some(Stop::DiskFull) => return Err("Stopped: the disk is almost full"),
                Some(Stop::FileFull) => return Err("Stopped: the file is full"),
                None => {}
            }
        }
    }

    fn write_header(&mut self) -> fs::Result<()> {
        self.file.seek(Seek::Start(0))?;
        self.file.write_all(&self.session.header())?;
        self.file.seek(Seek::End(0))?;
        Ok(())
    }

    fn finish(mut self) -> Result<(), &'static str> {
        self.write_header().and_then(|()| self.file.sync()).map_err(|_| "Cannot write the file")
    }
}

fn begin_playing(path: &str, name: String, from_ms: u64) -> Result<Playing, &'static str> {
    let mut file = File::open(path, Mode::Read).map_err(|_| "Cannot open the file")?;
    let size = file.metadata().map_err(|_| "Cannot open the file")?.size;
    let mut head = vec![0u8; wav::PARSE_LEN.min(size as usize)];
    read_full(&mut file, &mut head).map_err(|_| "Cannot read the file")?;
    let info = wav::parse(&head, size).map_err(|_| "Not a playable file")?;
    let channels = info.spec.channels as u8;
    let player = Player::open(Format { rate: info.spec.rate, channels }).map_err(|e| message(e, false))?;
    player.set_nonblocking(true).map_err(|e| message(e, false))?;
    let mut at = Playback::new(info);
    at.seek_ms(if from_ms >= at.duration_ms() { 0 } else { from_ms });
    Ok(Playing { player, file, name, at, channels, paused: false })
}

/// Fill `buf` from the current position; the number of bytes read is less only at the end of the file.
pub fn read_full(file: &mut File, buf: &mut [u8]) -> fs::Result<usize> {
    let mut got = 0;
    while got < buf.len() {
        match file.read(&mut buf[got..])? {
            0 => break,
            n => got += n,
        }
    }
    Ok(got)
}

impl Playing {
    /// Give the player what it has room for. True when everything has been played.
    fn pump(&mut self) -> Result<bool, &'static str> {
        if self.paused {
            return Ok(false);
        }
        let mut bytes = [0u8; CHUNK];
        let mut samples = [0i16; CHUNK / 2];
        loop {
            if self.at.at_end() {
                return Ok(self.player.position().map_or(true, |p| p.queued == 0));
            }
            let room = self.player.space().map_err(|e| message(e, false))? * 2;
            let want = self.at.next_read(room.min(CHUNK));
            if want < 2 * self.channels as usize {
                return Ok(false);
            }
            self.file.seek(Seek::Start(self.at.file_offset())).map_err(|_| "Cannot read the file")?;
            let got = read_full(&mut self.file, &mut bytes[..want]).map_err(|_| "Cannot read the file")?;
            if got < 2 * self.channels as usize {
                return Ok(true); // the file is shorter than it was
            }
            for (s, b) in samples.iter_mut().zip(bytes[..got].chunks_exact(2)) {
                *s = i16::from_le_bytes([b[0], b[1]]);
            }
            match self.player.write(&samples[..got / 2]) {
                Ok(0) | Err(audio::Error::WouldBlock) => return Ok(false),
                Ok(n) => self.at.advance(2 * n),
                Err(e) => return Err(message(e, false)),
            }
        }
    }
}

fn run(shared: &Shared) {
    let mut job = Job::None;
    loop {
        let commands = {
            let mut queue = shared.queue.lock();
            while queue.is_empty() && matches!(job, Job::None) {
                queue = shared.wake.wait(queue);
            }
            core::mem::take(&mut *queue)
        };
        let mut status = shared.status.lock().clone();
        let mut quit = false;
        for command in commands {
            status.error = None;
            status.done = status.done.wrapping_add(1);
            match command {
                Command::Record { path, folder } => {
                    end(&mut job, &mut status);
                    match begin_recording(&path, folder) {
                        Ok(t) => job = Job::Taking(t),
                        Err(e) => status.error = Some(e),
                    }
                }
                Command::Play { path, file, from_ms } => {
                    end(&mut job, &mut status);
                    match begin_playing(&path, file, from_ms) {
                        Ok(p) => job = Job::Playing(p),
                        Err(e) => status.error = Some(e),
                    }
                }
                Command::Pause(on) => match &mut job {
                    Job::Taking(t) => t.session.set_paused(on),
                    Job::Playing(p) => {
                        p.paused = on;
                        let r = if on { p.player.pause() } else { p.player.resume() };
                        if let Err(e) = r {
                            status.error = Some(message(e, false));
                        }
                    }
                    Job::None => {}
                },
                Command::Seek(ms) => {
                    if let Job::Playing(p) = &mut job {
                        if p.player.flush().is_ok() {
                            p.at.seek_ms(ms);
                        }
                    }
                }
                Command::Stop => end(&mut job, &mut status),
                Command::Quit => {
                    end(&mut job, &mut status);
                    quit = true;
                }
            }
        }
        let over = match &mut job {
            Job::Taking(t) => t.pump().map(|()| false),
            Job::Playing(p) => p.pump(),
            Job::None => Ok(false),
        };
        match over {
            Ok(false) => {}
            Ok(true) => {
                job = Job::None;
                status.left_at_ms = 0;
            }
            Err(e) => {
                end(&mut job, &mut status);
                status.error = Some(e);
            }
        }
        status.phase = match &job {
            Job::None => Phase::Idle,
            Job::Taking(t) => Phase::Recording { paused: t.session.paused(), ms: t.session.duration_ms(), bytes: t.bytes, levels: t.levels.clone() },
            Job::Playing(p) => Phase::Playing { file: p.name.clone(), paused: p.paused, ms: p.heard_ms() },
        };
        *shared.status.lock() = status;
        if quit {
            return;
        }
        if !matches!(job, Job::None) {
            sys::sleep_ms(TICK_MS);
        }
    }
}

/// End whatever runs: a recording gets its last header, playing falls silent.
fn end(job: &mut Job, status: &mut Status) {
    match core::mem::replace(job, Job::None) {
        Job::Taking(t) => {
            if let Err(e) = t.finish() {
                status.error = Some(e);
            }
            status.saved = status.saved.wrapping_add(1);
        }
        Job::Playing(p) => {
            status.left_at_ms = p.heard_ms();
            let _ = p.player.flush();
        }
        Job::None => {}
    }
}
