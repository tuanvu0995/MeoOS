//! Sound for apps: playing and recording through `/dev/dsp`, the master volume through `/dev/mixer`
//! (docs/system/audio-design.md, "Device files"; the raw calls are in user/lib/audio.c).
//!
//! ```ignore
//! let player = audio::Player::open(audio::Format { rate: 44100, channels: 2 })?;
//! player.write_all(&samples)?;         // i16, interleaved; waits while the buffer is full
//! player.pause(); player.resume();      // keeps what is buffered
//! player.flush();                       // a seek: drops what is buffered, without a click
//! let heard = player.position()?.heard(); // frames that have reached the loudspeaker
//! // dropping the player closes it; what was written still plays out
//!
//! let mic = audio::Recorder::open(1)?;  // needs the microphone permission: Err(Denied) without it
//! let n = mic.read(&mut samples)?;      // 48 kHz; waits for the first sample
//! let meter = audio::level(&samples[..n]);
//! ```
//!
//! Samples are always signed 16-bit. The parts without system calls (request numbers, error mapping,
//! position arithmetic, the level meter) are tested on the host with a stand-in for the device
//! (`tools/audio-test.sh`).
//!
//! A player of files or films uses [`output::Output`], which never waits and keeps the clock of what is heard.

#![cfg_attr(not(test), no_std)]

pub mod output;

use core::ffi::{c_char, c_int, c_long, c_ulong, c_void};

#[cfg(not(target_endian = "little"))]
compile_error!("samples are passed to the kernel as they lie in memory: little-endian only");

extern "C" {
    fn snd_open(path: *const c_char, flags: c_int) -> c_int;
    fn snd_ioctl(fd: c_int, request: c_ulong, arg: *mut c_void) -> c_long;
    fn snd_write(fd: c_int, buf: *const c_void, n: c_ulong) -> c_long;
    fn snd_read(fd: c_int, buf: *mut c_void, n: c_ulong) -> c_long;
    fn snd_set_nonblock(fd: c_int, on: c_int) -> c_int;
    fn snd_close(fd: c_int);
}

/// The request numbers of the device files: the same values as audio/dsp_core.h (the OSS interface).
pub mod request {
    pub const DSP_RESET: u32 = 0x5000;
    pub const DSP_SYNC: u32 = 0x5001;
    pub const DSP_SPEED: u32 = 0xC004_5002;
    pub const DSP_CHANNELS: u32 = 0xC004_5006;
    pub const DSP_SETFRAGMENT: u32 = 0xC004_500A;
    pub const DSP_GETOSPACE: u32 = 0x8010_500C;
    pub const DSP_GETISPACE: u32 = 0x8010_500D;
    pub const DSP_SETTRIGGER: u32 = 0x4004_5010;
    pub const DSP_GETPLAYVOL: u32 = 0x8004_5018;
    pub const DSP_SETPLAYVOL: u32 = 0xC004_5018;
    pub const DSP_GETPOS: u32 = 0x8018_5080;
    pub const MIXER_READ_VOLUME: u32 = 0x8004_4D00;
    pub const MIXER_WRITE_VOLUME: u32 = 0xC004_4D00;
    pub const MIXER_READ_MIC: u32 = 0x8004_4D07;
    pub const MIXER_READ_MUTE: u32 = 0x8004_4D80;
    pub const MIXER_WRITE_MUTE: u32 = 0xC004_4D80;
    pub const MIXER_READ_OUTPUT: u32 = 0x8004_4D81;
    pub const DSP_GETOUTPUT: u32 = 0x8004_5081;
    pub const PCM_ENABLE_OUTPUT: i32 = 2;
}

const O_RDONLY: c_int = 0;
const O_WRONLY: c_int = 1;

/// Why a sound call failed.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Error {
    /// The machine has no sound device (or the system was built without sound).
    NoDevice,
    /// Every stream is in use.
    Busy,
    /// No buffer memory is left for another stream.
    NoMemory,
    /// The app may not do this (recording without the microphone permission, changing the master volume
    /// without the settings permission).
    Denied,
    /// Nothing could be written without waiting (only after `set_nonblocking(true)`, or while paused).
    WouldBlock,
    /// A format the system does not take: rate outside 8000..=48000, channels other than 1 or 2.
    BadFormat,
    /// Any other error number of the kernel.
    Other(i32),
}

/// A negative result of the kernel as an `Error`.
pub fn error_from(result: i64) -> Error {
    match -result {
        2 | 19 => Error::NoDevice,
        11 => Error::WouldBlock,
        12 => Error::NoMemory,
        13 => Error::Denied,
        16 => Error::Busy,
        22 => Error::BadFormat,
        e => Error::Other(e as i32),
    }
}

pub type Result<T> = core::result::Result<T, Error>;

/// A stream's format. Samples are signed 16-bit, interleaved (left, right).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Format {
    /// Frames per second, 8000..=48000.
    pub rate: u32,
    /// 1 or 2.
    pub channels: u8,
}

impl Format {
    pub fn valid(&self) -> bool {
        (8000..=48000).contains(&self.rate) && (self.channels == 1 || self.channels == 2)
    }
}

/// Where a player is, read in one call so the numbers belong to the same moment.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
#[repr(C)]
pub struct Position {
    /// Frames the mixer has taken from this stream since it was opened.
    pub played: u64,
    /// The monotonic clock, in microseconds, at that moment.
    pub time_us: u64,
    /// Frames written and not yet taken.
    pub queued: u32,
    /// Frames between the mixer taking a frame and the loudspeaker (an estimate).
    pub delay: u32,
}

impl Position {
    /// Frames that have reached the loudspeaker.
    pub fn heard(&self) -> u64 {
        self.played.saturating_sub(self.delay as u64)
    }

    /// `heard()` as milliseconds of a stream with `rate` frames per second.
    pub fn heard_ms(&self, rate: u32) -> u64 {
        self.heard() * 1000 / rate.max(1) as u64
    }

    /// Frames written that have not been heard yet: the latency right now.
    pub fn pending(&self) -> u64 {
        self.queued as u64 + (self.played - self.heard())
    }
}

/// The argument of the buffer-size request for at least `bytes` bytes: a count of 4 KB pieces.
pub fn fragment_arg(bytes: usize) -> i32 {
    let pieces = bytes.div_ceil(4096).clamp(1, 0x7FFF);
    ((pieces as i32) << 16) | 12
}

/// A volume 0..=100 as the device files pass it (both sides the same), and back (the louder side).
pub fn pack_volume(percent: u8) -> i32 {
    let p = percent.min(100) as i32;
    p | p << 8
}

pub fn unpack_volume(v: i32) -> u8 {
    ((v & 0xFF).max(v >> 8 & 0xFF)).min(100) as u8
}

/// The level of a block of samples for a meter: the largest sample, 0..=100 percent of full scale.
pub fn level(samples: &[i16]) -> u8 {
    let peak = samples.iter().map(|s| (*s as i32).unsigned_abs()).max().unwrap_or(0);
    (peak * 100 / 32768).min(100) as u8
}

fn ioctl_int(fd: c_int, request: u32, value: i32) -> Result<i32> {
    let mut v = value;
    let r = unsafe { snd_ioctl(fd, request as c_ulong, &mut v as *mut i32 as *mut c_void) };
    if r < 0 { Err(error_from(r as i64)) } else { Ok(v) }
}

fn ioctl_none(fd: c_int, request: u32) -> Result<()> {
    let r = unsafe { snd_ioctl(fd, request as c_ulong, core::ptr::null_mut()) };
    if r < 0 { Err(error_from(r as i64)) } else { Ok(()) }
}

/// One playback stream. Dropping it closes the stream; what was written still plays out.
pub struct Player {
    fd: c_int,
    format: Format,
}

impl Player {
    /// Open a stream with the default buffer (16 KB).
    pub fn open(format: Format) -> Result<Player> {
        Player::open_with_buffer(format, 0)
    }

    /// Open a stream and ask for a buffer of `bytes` bytes (up to 128 KB; less may be granted: see
    /// [`Player::buffer_bytes`]). 0 is the default.
    pub fn open_with_buffer(format: Format, bytes: usize) -> Result<Player> {
        if !format.valid() {
            return Err(Error::BadFormat);
        }
        let mut p = Player::unformatted(bytes)?;
        p.set_format(format)?;
        Ok(p)
    }

    /// The device without a stream: nothing is allocated until the first write or position request.
    pub(crate) fn unformatted(bytes: usize) -> Result<Player> {
        let fd = unsafe { snd_open(b"/dev/dsp\0".as_ptr() as *const c_char, O_WRONLY) };
        if fd < 0 {
            return Err(error_from(fd as i64));
        }
        // from here on a failure closes the descriptor (Drop)
        let p = Player { fd, format: Format { rate: RECORD_RATE, channels: 2 } };
        if bytes != 0 {
            ioctl_int(fd, request::DSP_SETFRAGMENT, fragment_arg(bytes))?;
        }
        Ok(p)
    }

    /// Before the first write, or after `flush`: the kernel then takes another format on the same stream.
    pub(crate) fn set_format(&mut self, format: Format) -> Result<()> {
        if !format.valid() {
            return Err(Error::BadFormat);
        }
        if ioctl_int(self.fd, request::DSP_SPEED, format.rate as i32)? != format.rate as i32
            || ioctl_int(self.fd, request::DSP_CHANNELS, format.channels as i32)? != format.channels as i32
        {
            return Err(Error::BadFormat);
        }
        self.format = format;
        Ok(())
    }

    pub fn format(&self) -> Format {
        self.format
    }

    /// Write samples (interleaved). Waits while the buffer is full, unless non-blocking. Returns how many
    /// samples were taken.
    pub fn write(&self, samples: &[i16]) -> Result<usize> {
        let r = unsafe { snd_write(self.fd, samples.as_ptr() as *const c_void, (samples.len() * 2) as c_ulong) };
        if r < 0 { Err(error_from(r as i64)) } else { Ok(r as usize / 2) }
    }

    /// Write all of `samples`, waiting as long as it takes. Not for a non-blocking player.
    pub fn write_all(&self, mut samples: &[i16]) -> Result<()> {
        while !samples.is_empty() {
            let n = self.write(samples)?;
            if n == 0 {
                return Err(Error::Other(5));
            }
            samples = &samples[n..];
        }
        Ok(())
    }

    /// `true`: `write` takes what fits and fails with `WouldBlock` when nothing does.
    pub fn set_nonblocking(&self, on: bool) -> Result<()> {
        let r = unsafe { snd_set_nonblock(self.fd, on as c_int) };
        if r < 0 { Err(error_from(r as i64)) } else { Ok(()) }
    }

    /// Stop the sound (a 5 ms fade) and keep what is buffered.
    pub fn pause(&self) -> Result<()> {
        ioctl_int(self.fd, request::DSP_SETTRIGGER, 0).map(|_| ())
    }

    /// Go on after `pause`, with the next frame.
    pub fn resume(&self) -> Result<()> {
        ioctl_int(self.fd, request::DSP_SETTRIGGER, request::PCM_ENABLE_OUTPUT).map(|_| ())
    }

    /// Drop what is buffered (a seek, a stop): the sound fades out, what is written next fades in.
    pub fn flush(&self) -> Result<()> {
        ioctl_none(self.fd, request::DSP_RESET)
    }

    /// Wait until everything written was played (at most 10 s).
    pub fn drain(&self) -> Result<()> {
        ioctl_none(self.fd, request::DSP_SYNC)
    }

    pub fn position(&self) -> Result<Position> {
        let mut pos = Position::default();
        let r = unsafe { snd_ioctl(self.fd, request::DSP_GETPOS as c_ulong, &mut pos as *mut Position as *mut c_void) };
        if r < 0 { Err(error_from(r as i64)) } else { Ok(pos) }
    }

    fn space_info(&self) -> Result<[i32; 4]> {
        let mut info = [0i32; 4]; // fragments, fragstotal, fragsize, bytes
        let r = unsafe { snd_ioctl(self.fd, request::DSP_GETOSPACE as c_ulong, info.as_mut_ptr() as *mut c_void) };
        if r < 0 { Err(error_from(r as i64)) } else { Ok(info) }
    }

    /// Samples that can be written now without waiting.
    pub fn space(&self) -> Result<usize> {
        Ok(self.space_info()?[3].max(0) as usize / 2)
    }

    /// The size of the buffer that was granted, in bytes.
    pub fn buffer_bytes(&self) -> Result<usize> {
        let info = self.space_info()?;
        Ok((info[1].max(0) as usize) * (info[2].max(0) as usize))
    }

    /// Where the sound goes, asked on this descriptor: nothing new is opened.
    pub fn sink(&self) -> Result<Sink> {
        ioctl_int(self.fd, request::DSP_GETOUTPUT, 0).map(Sink::from_kernel)
    }

    /// This stream's volume, 0..=100. It multiplies with the master volume.
    pub fn set_volume(&self, percent: u8) -> Result<()> {
        ioctl_int(self.fd, request::DSP_SETPLAYVOL, pack_volume(percent)).map(|_| ())
    }

    pub fn volume(&self) -> Result<u8> {
        ioctl_int(self.fd, request::DSP_GETPLAYVOL, 0).map(unpack_volume)
    }
}

impl Drop for Player {
    fn drop(&mut self) {
        unsafe { snd_close(self.fd) }
    }
}

/// The rate of every recording.
pub const RECORD_RATE: u32 = 48000;

/// Recording from the microphone, at 48 kHz. The app needs the microphone permission: declare it in the
/// manifest; the user is asked the first time. Dropping the recorder ends the recording.
pub struct Recorder {
    fd: c_int,
    channels: u8,
}

impl Recorder {
    /// Start recording with 1 or 2 channels. `Denied`: the app may not use the microphone.
    pub fn open(channels: u8) -> Result<Recorder> {
        if channels != 1 && channels != 2 {
            return Err(Error::BadFormat);
        }
        let fd = unsafe { snd_open(b"/dev/dsp\0".as_ptr() as *const c_char, O_RDONLY) };
        if fd < 0 {
            return Err(error_from(fd as i64));
        }
        let r = Recorder { fd, channels }; // from here on a failure closes the descriptor (Drop)
        if ioctl_int(fd, request::DSP_CHANNELS, channels as i32)? != channels as i32 {
            return Err(Error::BadFormat);
        }
        Ok(r)
    }

    pub fn format(&self) -> Format {
        Format { rate: RECORD_RATE, channels: self.channels }
    }

    /// Read recorded samples (interleaved): waits for the first, returns how many were read. `Denied` when
    /// the user took the permission away while recording: the recording is over.
    pub fn read(&self, samples: &mut [i16]) -> Result<usize> {
        let r = unsafe { snd_read(self.fd, samples.as_mut_ptr() as *mut c_void, (samples.len() * 2) as c_ulong) };
        if r < 0 { Err(error_from(r as i64)) } else { Ok(r as usize / 2) }
    }

    /// `true`: `read` returns what is there and fails with `WouldBlock` when nothing is.
    pub fn set_nonblocking(&self, on: bool) -> Result<()> {
        let r = unsafe { snd_set_nonblock(self.fd, on as c_int) };
        if r < 0 { Err(error_from(r as i64)) } else { Ok(()) }
    }

    /// Samples that can be read now without waiting.
    pub fn available(&self) -> Result<usize> {
        let mut info = [0i32; 4];
        let r = unsafe { snd_ioctl(self.fd, request::DSP_GETISPACE as c_ulong, info.as_mut_ptr() as *mut c_void) };
        if r < 0 { Err(error_from(r as i64)) } else { Ok(info[3].max(0) as usize / 2) }
    }
}

impl Drop for Recorder {
    fn drop(&mut self) {
        unsafe { snd_close(self.fd) }
    }
}

fn mixer_call(request: u32, value: i32) -> Result<i32> {
    let fd = unsafe { snd_open(b"/dev/mixer\0".as_ptr() as *const c_char, O_RDONLY) };
    if fd < 0 {
        return Err(error_from(fd as i64));
    }
    let r = ioctl_int(fd, request, value);
    unsafe { snd_close(fd) };
    r
}

/// The master volume, 0..=100.
pub fn master_volume() -> Result<u8> {
    mixer_call(request::MIXER_READ_VOLUME, 0).map(unpack_volume)
}

/// Set the master volume: a system setting, so the app needs the settings permission (`Denied` without).
pub fn set_master_volume(percent: u8) -> Result<()> {
    mixer_call(request::MIXER_WRITE_VOLUME, pack_volume(percent)).map(|_| ())
}

pub fn muted() -> Result<bool> {
    mixer_call(request::MIXER_READ_MUTE, 0).map(|v| v != 0)
}

pub fn set_muted(on: bool) -> Result<()> {
    mixer_call(request::MIXER_WRITE_MUTE, on as i32).map(|_| ())
}

/// Where the sound goes.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Sink {
    /// The machine has no sound device: streams go on at their normal pace and nothing is heard.
    None,
    /// The device takes the sound.
    Heard,
    /// The device takes nothing: streams go on at their normal pace, but nothing is heard. An app can say
    /// that there is no sound output. It is how things were the last time something played.
    Stalled,
}

impl Sink {
    fn from_kernel(v: i32) -> Sink {
        match v {
            1 => Sink::Heard,
            2 => Sink::Stalled,
            _ => Sink::None,
        }
    }
}

/// Where the sound goes, for a program that has no stream of its own open ([`Player::sink`] otherwise).
pub fn sink() -> Result<Sink> {
    mixer_call(request::MIXER_READ_OUTPUT, 0).map(Sink::from_kernel)
}

/// The input (microphone) volume, 0..=100.
pub fn input_volume() -> Result<u8> {
    mixer_call(request::MIXER_READ_MIC, 0).map(unpack_volume)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::fake_snd as fake;

    #[test]
    fn numbers_and_helpers() {
        // direction << 30 | size << 16 | group << 8 | number, as audio/dsp_core.h builds them
        let io = |dir: u32, size: u32, group: u8, nr: u32| dir << 30 | size << 16 | (group as u32) << 8 | nr;
        assert_eq!(request::DSP_SPEED, io(3, 4, b'P', 2));
        assert_eq!(request::DSP_CHANNELS, io(3, 4, b'P', 6));
        assert_eq!(request::DSP_SETFRAGMENT, io(3, 4, b'P', 10));
        assert_eq!((request::DSP_GETOSPACE, request::DSP_GETISPACE), (io(2, 16, b'P', 12), io(2, 16, b'P', 13)));
        assert_eq!(request::DSP_SETTRIGGER, io(1, 4, b'P', 16));
        assert_eq!((request::DSP_GETPLAYVOL, request::DSP_SETPLAYVOL), (io(2, 4, b'P', 24), io(3, 4, b'P', 24)));
        assert_eq!(request::DSP_GETPOS, io(2, core::mem::size_of::<Position>() as u32, b'P', 0x80));
        assert_eq!((request::MIXER_READ_VOLUME, request::MIXER_WRITE_VOLUME), (io(2, 4, b'M', 0), io(3, 4, b'M', 0)));
        assert_eq!((request::MIXER_READ_MUTE, request::MIXER_WRITE_MUTE), (io(2, 4, b'M', 0x80), io(3, 4, b'M', 0x80)));
        assert_eq!(request::MIXER_READ_MIC, io(2, 4, b'M', 7));
        assert_eq!(request::MIXER_READ_OUTPUT, io(2, 4, b'M', 0x81));
        assert_eq!(request::DSP_GETOUTPUT, io(2, 4, b'P', 0x81));
        assert_eq!(core::mem::size_of::<Position>(), 24);

        assert_eq!(fragment_arg(1), 1 << 16 | 12);
        assert_eq!(fragment_arg(4096), 1 << 16 | 12);
        assert_eq!(fragment_arg(4097), 2 << 16 | 12);
        assert_eq!(fragment_arg(128 * 1024), 32 << 16 | 12);
        assert_eq!(fragment_arg(usize::MAX), 0x7FFF << 16 | 12);
        assert_eq!((pack_volume(60), pack_volume(200)), (0x3C3C, 0x6464));
        assert_eq!((unpack_volume(0x3C3C), unpack_volume(0x1450), unpack_volume(0x5014), unpack_volume(0xFFFF)), (60, 80, 80, 100));
        assert_eq!((level(&[]), level(&[0, 0]), level(&[16384, -100]), level(&[-32768]), level(&[5, 32767])), (0, 0, 50, 100, 99));

        assert_eq!(error_from(-19), Error::NoDevice);
        assert_eq!((error_from(-11), error_from(-12), error_from(-13), error_from(-16)), (Error::WouldBlock, Error::NoMemory, Error::Denied, Error::Busy));
        assert_eq!((error_from(-22), error_from(-5)), (Error::BadFormat, Error::Other(5)));
    }

    #[test]
    fn position_arithmetic() {
        let p = Position { played: 48_000, time_us: 1, queued: 4_800, delay: 968 };
        assert_eq!((p.heard(), p.heard_ms(48_000), p.pending()), (47_032, 979, 5_768));
        let start = Position { played: 100, time_us: 0, queued: 0, delay: 968 };
        assert_eq!((start.heard(), start.pending()), (0, 100)); // nothing has reached the loudspeaker yet
        assert_eq!(Position::default().heard_ms(0), 0); // no division by zero
    }

    #[test]
    fn player_talks_to_the_device() {
        let _guard = fake::reset();
        assert_eq!(Player::open(Format { rate: 7999, channels: 2 }).err(), Some(Error::BadFormat));
        assert_eq!(Player::open(Format { rate: 44100, channels: 3 }).err(), Some(Error::BadFormat));
        assert_eq!(fake::state().opens, 0); // refused before any call

        let p = Player::open_with_buffer(Format { rate: 44100, channels: 2 }, 40_000).unwrap();
        {
            let s = fake::state();
            assert_eq!((s.rate, s.channels, s.fragment), (44100, 2, 10 << 16 | 12));
            assert_eq!(s.open_flags, 1); // write only
        }
        assert_eq!(p.buffer_bytes(), Ok(40_960));
        assert_eq!(p.space(), Ok(20_480));
        assert_eq!(p.write(&[1, 2, 3, 4]), Ok(4));
        assert_eq!(fake::state().written, [1, 0, 2, 0, 3, 0, 4, 0]); // little-endian bytes
        assert_eq!(p.space(), Ok(20_476));

        // a full buffer: a partial write, then write_all gives up instead of spinning
        fake::set(|s| s.room = 4);
        assert_eq!(p.write(&[5, 6, 7, 8]), Ok(2));
        assert_eq!(p.write_all(&[9, 9]).err(), Some(Error::Other(5)));
        fake::set(|s| s.nonblock_full = true);
        assert_eq!(p.set_nonblocking(true), Ok(()));
        assert_eq!(p.write(&[1]).err(), Some(Error::WouldBlock));
        assert!(fake::state().nonblock);

        assert_eq!((p.pause(), fake::state().trigger), (Ok(()), 0));
        assert_eq!((p.resume(), fake::state().trigger), (Ok(()), 2));
        assert_eq!((p.set_volume(70), p.volume()), (Ok(()), Ok(70)));
        assert_eq!((p.flush(), fake::state().resets), (Ok(()), 1));
        assert_eq!(fake::state().written.len(), 0);
        assert_eq!((p.drain(), fake::state().syncs), (Ok(()), 1));
        fake::set(|s| s.pos = Position { played: 9_000, time_us: 77, queued: 10, delay: 900 });
        assert_eq!(p.position().map(|x| (x.heard(), x.time_us)), Ok((8_100, 77)));
        assert_eq!(fake::state().closes, 0);
        drop(p);
        assert_eq!(fake::state().closes, 1);
    }

    #[test]
    fn failures_close_the_descriptor() {
        let _guard = fake::reset();
        fake::set(|s| s.open_error = -19);
        assert_eq!(Player::open(Format { rate: 48000, channels: 2 }).err(), Some(Error::NoDevice));
        assert_eq!((fake::state().opens, fake::state().closes), (1, 0)); // nothing was opened, nothing to close
        fake::set(|s| s.open_error = 0);
        fake::set(|s| s.fixed_rate = 48000); // a device that answers with another rate than asked
        assert_eq!(Player::open(Format { rate: 22050, channels: 1 }).err(), Some(Error::BadFormat));
        assert_eq!((fake::state().opens, fake::state().closes), (2, 1));
        fake::set(|s| s.fixed_rate = 0);
        fake::set(|s| s.ioctl_error = -12); // no buffer memory at the first request that opens the stream
        assert_eq!(Player::open(Format { rate: 48000, channels: 2 }).err(), Some(Error::NoMemory));
        assert_eq!((fake::state().opens, fake::state().closes), (3, 2));
    }

    #[test]
    fn mixer() {
        let _guard = fake::reset();
        fake::set(|s| s.master = 60);
        assert_eq!((master_volume(), muted(), input_volume()), (Ok(60), Ok(false), Ok(80)));
        assert_eq!((set_master_volume(35), master_volume()), (Ok(()), Ok(35)));
        assert_eq!((set_muted(true), muted()), (Ok(()), Ok(true)));
        assert_eq!((fake::state().opens, fake::state().closes), (7, 7)); // every call closes its descriptor
        fake::set(|s| s.mixer_write_error = -13); // no settings permission
        assert_eq!(set_master_volume(90).err(), Some(Error::Denied));
        assert_eq!(master_volume(), Ok(35));
        assert_eq!((fake::state().opens, fake::state().closes), (9, 9));
        let p = Player::open(Format { rate: 48000, channels: 2 }).unwrap();
        for (value, meant) in [(0, Sink::None), (1, Sink::Heard), (2, Sink::Stalled)] {
            fake::set(|s| s.output = value);
            assert_eq!((sink(), p.sink()), (Ok(meant), Ok(meant)));
        }
    }

    #[test]
    fn recorder_talks_to_the_device() {
        let _guard = fake::reset();
        assert_eq!(Recorder::open(3).err(), Some(Error::BadFormat));
        assert_eq!(fake::state().opens, 0);
        fake::set(|s| s.open_error = -13); // no microphone permission
        assert_eq!(Recorder::open(1).err(), Some(Error::Denied));
        fake::set(|s| s.open_error = 0);

        let r = Recorder::open(1).unwrap();
        assert_eq!((fake::state().open_flags, fake::state().channels), (0, 1)); // read only, mono
        assert_eq!(r.format(), Format { rate: 48000, channels: 1 });
        fake::set(|s| s.recorded = [100i16, -200, 16384, 7].iter().flat_map(|v| v.to_le_bytes()).collect());
        assert_eq!(r.available(), Ok(4));
        let mut buf = [0i16; 3];
        assert_eq!(r.read(&mut buf), Ok(3));
        assert_eq!((buf, level(&buf)), ([100, -200, 16384], 50));
        assert_eq!((r.read(&mut buf), buf[0]), (Ok(1), 7));
        assert_eq!(r.set_nonblocking(true), Ok(()));
        assert_eq!(r.read(&mut buf).err(), Some(Error::WouldBlock)); // nothing there, not waiting
        fake::set(|s| s.read_error = -13); // the user switched the permission off
        assert_eq!(r.read(&mut buf).err(), Some(Error::Denied));
        assert_eq!(fake::state().closes, 0);
        drop(r);
        assert_eq!(fake::state().closes, 1);
    }
}
