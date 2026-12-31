//! The loudspeaker of the system behind the player's trait.

use alloc::boxed::Box;
use c3audio::output::{Output, SoundDevice};
use c3audio::{Format, Sink};
use video_core::{Heard, Lost, Speaker};

struct Loudspeaker(Output);

/// The sound device, opened before the film is read: a restricted player cannot open it. The format is set when the
/// file has told it.
pub struct Early(Option<SoundDevice>);

impl Early {
    pub fn open() -> Early {
        Early(SoundDevice::open().ok())
    }

    /// A stereo output at this rate, once; `None` without a sound device, or for a rate it does not take.
    pub fn take(&mut self, rate: u32) -> Option<Box<dyn Speaker>> {
        let output = Output::with_device(self.0.take()?, Format { rate, channels: 2 }).ok()?;
        Some(Box::new(Loudspeaker(output)))
    }
}

fn lost<T>(result: c3audio::Result<T>) -> Result<T, Lost> {
    result.map_err(|_| Lost)
}

impl Speaker for Loudspeaker {
    fn write(&mut self, samples: &[i16]) -> Result<usize, Lost> {
        lost(self.0.write(samples))
    }

    fn silence(&mut self, frames: u64) -> Result<(), Lost> {
        lost(self.0.silence(frames))
    }

    fn pause(&mut self) -> Result<(), Lost> {
        lost(self.0.pause())
    }

    fn resume(&mut self) -> Result<(), Lost> {
        lost(self.0.resume())
    }

    fn flush(&mut self) -> Result<(), Lost> {
        lost(self.0.flush())
    }

    fn heard(&mut self) -> Result<Heard, Lost> {
        // the clock is read now, so what it says needs no carrying forward from `time_us`
        lost(self.0.clock()).map(|c| Heard { frames: c.frames, queued: c.queued })
    }

    fn written(&self) -> u64 {
        self.0.written()
    }

    fn finish(&mut self) {
        self.0.finish();
    }

    fn set_volume(&mut self, percent: u8) -> Result<(), Lost> {
        lost(self.0.set_volume(percent))
    }

    fn underruns(&self) -> u32 {
        self.0.underruns()
    }

    fn silent(&self) -> bool {
        self.0.sink().is_some_and(|s| s != Sink::Heard)
    }
}
