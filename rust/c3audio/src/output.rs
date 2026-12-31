//! Feeding decoded sound to the loudspeaker: what a player of files or of films needs, without a window, a thread
//! or a decoder. The caller decodes, [`Output::write`]s what it has, and asks [`Output::clock`] where the sound is.
//!
//! Nothing here ever waits. A frame is one sample per channel; samples are interleaved `i16`. "Since the last
//! flush" means since the output was opened or [`Output::flush`] was called last.

use super::{Error, Format, Player, Position, Result, Sink};

/// The buffer asked of the system, in bytes: 0.68 s at 48 kHz stereo, which is how far writing can run ahead.
pub const BUFFER_BYTES: usize = 128 * 1024;

/// The device under an [`Output`]: a [`Player`] that does not wait, or a stand-in in a test.
pub trait Device {
    /// Takes what fits and returns the number of samples taken.
    fn write(&mut self, samples: &[i16]) -> Result<usize>;
    fn position(&self) -> Result<Position>;
    fn pause(&mut self) -> Result<()>;
    fn resume(&mut self) -> Result<()>;
    fn flush(&mut self) -> Result<()>;
    fn set_volume(&mut self, percent: u8) -> Result<()>;
    fn sink(&self) -> Result<Sink>;
}

impl Device for Player {
    fn write(&mut self, samples: &[i16]) -> Result<usize> {
        Player::write(self, samples)
    }
    fn position(&self) -> Result<Position> {
        Player::position(self)
    }
    fn pause(&mut self) -> Result<()> {
        Player::pause(self)
    }
    fn resume(&mut self) -> Result<()> {
        Player::resume(self)
    }
    fn flush(&mut self) -> Result<()> {
        Player::flush(self)
    }
    fn set_volume(&mut self, percent: u8) -> Result<()> {
        Player::set_volume(self, percent)
    }
    fn sink(&self) -> Result<Sink> {
        Player::sink(self)
    }
}

/// Where the sound is.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct Clock {
    /// Frames heard since the last flush. Never goes back; stands still while paused or out of samples. The last
    /// few (the device's own delay) are not counted when the sound ends.
    pub frames: u64,
    /// The monotonic clock, in microseconds, at the moment `frames` was true.
    pub time_us: u64,
    /// Frames accepted and not yet taken by the mixer, silence that waits included.
    pub queued: u64,
}

pub struct Output<D: Device = Player> {
    /// `None` once the device failed.
    device: Option<D>,
    format: Format,
    /// The device's count of frames taken when the last flush happened.
    base: u64,
    /// Frames the device accepted since then.
    written: u64,
    heard: u64,
    /// Frames of silence that are asked for and not yet written.
    silence: u64,
    paused: bool,
    finishing: bool,
    /// Samples are in the device; an empty device then is an underrun.
    fed: bool,
    underruns: u32,
}

/// The sound device opened before the format is known: for a program that has to open its files and devices
/// before it gives the right to do so away. It takes no stream until [`Output::with_device`].
pub struct SoundDevice {
    player: Player,
}

impl SoundDevice {
    pub fn open() -> Result<SoundDevice> {
        let player = Player::unformatted(BUFFER_BYTES)?;
        player.set_nonblocking(true)?;
        Ok(SoundDevice { player })
    }
}

impl Output<Player> {
    pub fn open(format: Format) -> Result<Output<Player>> {
        if !format.valid() {
            return Err(Error::BadFormat);
        }
        Output::with_device(SoundDevice::open()?, format)
    }

    /// An output of this format on an open device. A failure closes the device.
    pub fn with_device(mut device: SoundDevice, format: Format) -> Result<Output<Player>> {
        device.player.set_format(format)?;
        Ok(Output::over(device.player, format))
    }

    /// Gives the device back, for an output of another rate or number of channels: what is not heard yet is
    /// dropped, the descriptor stays open.
    pub fn into_device(mut self) -> Result<SoundDevice> {
        self.flush()?;
        if self.paused {
            self.resume()?;
        }
        let player = self.device.take().ok_or(Error::NoDevice)?;
        Ok(SoundDevice { player })
    }
}

impl<D: Device> Output<D> {
    pub fn over(device: D, format: Format) -> Output<D> {
        Output {
            device: Some(device),
            format,
            base: 0,
            written: 0,
            heard: 0,
            silence: 0,
            paused: false,
            finishing: false,
            fed: false,
            underruns: 0,
        }
    }

    pub fn format(&self) -> Format {
        self.format
    }

    /// Frames accepted since the last flush: the place in the sound where the next write goes.
    pub fn written(&self) -> u64 {
        self.written + self.silence
    }

    /// How often the sound ran out before it was finished.
    pub fn underruns(&self) -> u32 {
        self.underruns
    }

    pub fn is_paused(&self) -> bool {
        self.paused
    }

    /// Runs a call on the device; a failure that is not "no room" ends the device for good.
    fn on<T>(&mut self, call: impl FnOnce(&mut D) -> Result<T>) -> Result<T> {
        let device = self.device.as_mut().ok_or(Error::NoDevice)?;
        let result = call(device);
        if result.as_ref().is_err_and(|e| *e != Error::WouldBlock) {
            self.device = None;
        }
        result
    }

    /// Frames of `samples` the device takes now; 0 when it is full.
    fn give(&mut self, samples: &[i16]) -> Result<usize> {
        let channels = usize::from(self.format.channels);
        match self.on(|d| d.write(samples)) {
            Ok(n) => {
                let frames = n / channels;
                self.written += frames as u64;
                self.fed |= frames > 0;
                Ok(frames)
            }
            Err(Error::WouldBlock) => Ok(0),
            Err(e) => Err(e),
        }
    }

    /// Writes waiting silence. True when none is left.
    fn pour_silence(&mut self) -> Result<bool> {
        const ZEROS: [i16; 1024] = [0; 1024];
        while self.silence > 0 {
            let channels = u64::from(self.format.channels);
            let frames = self.silence.min(ZEROS.len() as u64 / channels);
            let taken = self.give(&ZEROS[..(frames * channels) as usize])? as u64;
            self.silence -= taken;
            if taken == 0 {
                return Ok(false);
            }
        }
        Ok(true)
    }

    /// Takes what fits of `samples` (whole frames) and returns the number of frames taken, 0 when the buffer is
    /// full. Never waits.
    pub fn write(&mut self, samples: &[i16]) -> Result<usize> {
        self.finishing = false;
        if !self.pour_silence()? {
            return Ok(0);
        }
        let whole = samples.len() - samples.len() % usize::from(self.format.channels);
        if whole == 0 {
            return Ok(0);
        }
        self.give(&samples[..whole])
    }

    /// `frames` of silence, after what was written. Written as room comes, by the calls that follow.
    pub fn silence(&mut self, frames: u64) -> Result<()> {
        self.finishing = false;
        self.silence += frames;
        self.pour_silence().map(|_| ())
    }

    /// Stops the sound and keeps what is buffered.
    pub fn pause(&mut self) -> Result<()> {
        self.on(|d| d.pause())?;
        self.paused = true;
        Ok(())
    }

    pub fn resume(&mut self) -> Result<()> {
        self.on(|d| d.resume())?;
        self.paused = false;
        Ok(())
    }

    /// Drops everything that is not heard yet, for a seek. The clock starts again at 0; a paused output stays
    /// paused.
    pub fn flush(&mut self) -> Result<()> {
        self.on(|d| d.flush())?;
        let at = self.on(|d| d.position())?;
        self.base = at.played;
        self.written = 0;
        self.heard = 0;
        self.silence = 0;
        self.finishing = false;
        self.fed = false;
        if self.paused {
            self.on(|d| d.pause())?;
        }
        Ok(())
    }

    pub fn set_volume(&mut self, percent: u8) -> Result<()> {
        self.on(|d| d.set_volume(percent))
    }

    /// Where the sound is now. Also writes waiting silence and notices an underrun, so call it regularly.
    pub fn clock(&mut self) -> Result<Clock> {
        self.pour_silence()?;
        let at = self.on(|d| d.position())?;
        let heard = at.heard().saturating_sub(self.base).min(self.written);
        self.heard = self.heard.max(heard);
        if self.fed && at.queued == 0 && !self.paused && !self.finishing && self.silence == 0 {
            self.underruns += 1;
            self.fed = false; // once for each time it runs out
        }
        Ok(Clock { frames: self.heard, time_us: at.time_us, queued: u64::from(at.queued) + self.silence })
    }

    /// No more sound follows: what is queued plays out, and running out is not an underrun.
    pub fn finish(&mut self) {
        self.finishing = true;
    }

    /// After [`Output::finish`]: has everything been handed to the loudspeaker? Never waits. The system takes
    /// the samples also when no sound comes out (see [`Output::sink`]), so this comes true then too.
    pub fn done(&mut self) -> Result<bool> {
        let clock = self.clock()?;
        Ok(self.finishing && !self.paused && clock.queued == 0)
    }

    /// Where the sound goes; `None` when that cannot be asked (a failure here does not end the device: a
    /// restricted process may be refused the question).
    pub fn sink(&self) -> Option<Sink> {
        self.device.as_ref().and_then(|d| d.sink().ok())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A device with a buffer of `room` samples that the test empties by hand.
    #[derive(Default)]
    struct Fake {
        room: usize,
        queued: usize,
        played: u64,
        delay: u32,
        paused: bool,
        lost: bool,
        silent_samples: usize,
        now: u64,
    }

    impl Fake {
        /// The mixer takes `frames` of stereo.
        fn play(&mut self, frames: usize) {
            let n = frames.min(self.queued / 2);
            self.queued -= n * 2;
            self.played += n as u64;
        }
    }

    impl Device for Fake {
        fn write(&mut self, samples: &[i16]) -> Result<usize> {
            if self.lost {
                return Err(Error::Other(5));
            }
            let n = samples.len().min(self.room - self.queued);
            if n == 0 {
                return Err(Error::WouldBlock);
            }
            self.queued += n;
            self.silent_samples += samples[..n].iter().filter(|&&s| s == 0).count();
            Ok(n)
        }
        fn position(&self) -> Result<Position> {
            if self.lost {
                return Err(Error::NoDevice);
            }
            Ok(Position { played: self.played, time_us: 7 + self.now, queued: (self.queued / 2) as u32, delay: self.delay })
        }
        fn pause(&mut self) -> Result<()> {
            self.paused = true;
            Ok(())
        }
        fn resume(&mut self) -> Result<()> {
            self.paused = false;
            Ok(())
        }
        fn flush(&mut self) -> Result<()> {
            self.queued = 0;
            Ok(())
        }
        fn set_volume(&mut self, _: u8) -> Result<()> {
            Ok(())
        }
        fn sink(&self) -> Result<Sink> {
            if self.lost { Err(Error::Denied) } else { Ok(Sink::Stalled) }
        }
    }

    fn output(room: usize) -> Output<Fake> {
        Output::over(Fake { room, ..Fake::default() }, Format { rate: 48000, channels: 2 })
    }

    fn fake(o: &mut Output<Fake>) -> &mut Fake {
        o.device.as_mut().unwrap()
    }

    #[test]
    fn writes_what_fits_and_counts_what_is_heard() {
        let mut o = output(200);
        assert_eq!(o.write(&[1; 301]), Ok(100));
        assert_eq!(o.write(&[1; 300]), Ok(0));
        fake(&mut o).play(40);
        fake(&mut o).delay = 10;
        assert_eq!(o.clock(), Ok(Clock { frames: 30, time_us: 7, queued: 60 }));
        // a longer delay does not take the clock back
        fake(&mut o).delay = 30;
        assert_eq!(o.clock().unwrap().frames, 30);
        assert_eq!(o.written(), 100);
    }

    #[test]
    fn counts_each_underrun_once_and_goes_on() {
        let mut o = output(200);
        assert_eq!(o.clock().unwrap().frames, 0);
        o.write(&[1; 100]).unwrap();
        fake(&mut o).play(50);
        o.clock().unwrap();
        o.clock().unwrap();
        assert_eq!(o.underruns(), 1);
        o.write(&[1; 100]).unwrap();
        fake(&mut o).play(50);
        assert_eq!(o.clock().unwrap().frames, 100);
        assert_eq!(o.underruns(), 2);
    }

    #[test]
    fn silence_is_written_as_room_comes_and_before_what_follows() {
        let mut o = output(200);
        o.silence(150).unwrap();
        assert_eq!((fake(&mut o).queued, o.written()), (200, 150));
        assert_eq!(o.write(&[1; 20]), Ok(0));
        fake(&mut o).play(100);
        assert_eq!(o.write(&[1; 20]), Ok(10));
        assert_eq!(fake(&mut o).silent_samples, 300);
        assert_eq!(o.written(), 160);
    }

    #[test]
    fn a_flush_starts_the_clock_again_and_keeps_the_pause() {
        let mut o = output(200);
        o.write(&[1; 200]).unwrap();
        fake(&mut o).play(60);
        o.pause().unwrap();
        fake(&mut o).paused = false;
        o.flush().unwrap();
        assert!(fake(&mut o).paused && o.is_paused());
        assert_eq!(o.clock(), Ok(Clock { frames: 0, time_us: 7, queued: 0 }));
        o.write(&[1; 100]).unwrap();
        fake(&mut o).play(20);
        assert_eq!(o.clock().unwrap().frames, 20);
    }

    #[test]
    fn finishing_plays_out_without_an_underrun() {
        let mut o = output(200);
        o.write(&[1; 100]).unwrap();
        o.finish();
        assert_eq!(o.done(), Ok(false));
        fake(&mut o).play(50);
        assert_eq!(o.done(), Ok(true));
        assert_eq!(o.underruns(), 0);
    }

    #[test]
    fn a_device_opened_first_takes_one_format_after_another() {
        use crate::fake_snd as fake_device;
        let _one = fake_device::reset();
        let device = SoundDevice::open().unwrap();
        let s = fake_device::state();
        assert_eq!((s.opens, s.rate, s.channels, s.nonblock), (1, 0, 0, true));
        assert_eq!(s.fragment, super::super::fragment_arg(BUFFER_BYTES));

        let o = Output::with_device(device, Format { rate: 44100, channels: 1 }).unwrap();
        assert_eq!((fake_device::state().rate, fake_device::state().channels), (44100, 1));
        let device = o.into_device().unwrap();
        let mut o = Output::with_device(device, Format { rate: 48000, channels: 2 }).unwrap();
        let s = fake_device::state();
        assert_eq!((s.opens, s.closes, s.resets, s.rate, s.channels), (1, 0, 1, 48000, 2));
        // the device counts the frames of the new stream from 0
        assert_eq!(o.write(&[1; 20]), Ok(10));
        fake_device::set(|s| s.pos.played = 4);
        assert_eq!(o.clock().unwrap().frames, 4);
        drop(o);
        assert_eq!(fake_device::state().closes, 1);
    }

    #[test]
    fn a_lost_device_is_an_error_from_then_on() {
        let mut o = output(200);
        assert_eq!(o.sink(), Some(Sink::Stalled));
        fake(&mut o).lost = true;
        assert_eq!(o.sink(), None); // refused: the device is not given up for it
        assert_eq!(o.write(&[1; 10]), Err(Error::Other(5)));
        assert_eq!(o.write(&[1; 10]), Err(Error::NoDevice));
        assert_eq!(o.clock(), Err(Error::NoDevice));
        assert_eq!(o.pause(), Err(Error::NoDevice));
    }
}
