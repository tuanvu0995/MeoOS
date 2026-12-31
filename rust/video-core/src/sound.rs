//! The sound of a film: the packets of its track become samples at the right place in the loudspeaker's queue, and
//! what the loudspeaker has played tells the time of the film.
//!
//! Frame `n` written after the last restart is heard at `origin + n / rate` of the film. Sound before the origin is
//! decoded and thrown away, sound that starts later or is missing is replaced by silence, so that this stays true.

use alloc::boxed::Box;
use alloc::collections::VecDeque;
use alloc::vec::Vec;
use c3container::Packet;

/// The device or the stream failed; the film goes on without sound.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Lost;

/// Where the loudspeaker is, in frames since the last flush.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Heard {
    pub frames: u64,
    /// Accepted and not yet taken, silence included.
    pub queued: u64,
}

/// The loudspeaker: `c3audio::output::Output` in the program, a stand-in in the tests. Stereo.
pub trait Speaker {
    /// Takes what fits and returns the number of frames, 0 when full. Never waits.
    fn write(&mut self, samples: &[i16]) -> Result<usize, Lost>;
    /// Silence after what was written, written as room comes.
    fn silence(&mut self, frames: u64) -> Result<(), Lost>;
    fn pause(&mut self) -> Result<(), Lost>;
    fn resume(&mut self) -> Result<(), Lost>;
    /// Drop what is not heard yet. The count starts at 0 again; a paused speaker stays paused.
    fn flush(&mut self) -> Result<(), Lost>;
    fn heard(&mut self) -> Result<Heard, Lost>;
    /// Frames accepted since the last flush, silence included.
    fn written(&self) -> u64;
    /// No more sound follows, so running out is not an underrun.
    fn finish(&mut self);
    fn set_volume(&mut self, percent: u8) -> Result<(), Lost>;
    fn underruns(&self) -> u32;
    /// Nothing comes out although the sound goes on: no sound device, or one that takes nothing.
    fn silent(&self) -> bool {
        false
    }
}

/// A sound decoder that gives interleaved stereo.
pub trait DecodeSound {
    /// Frames per second of what `decode` gives.
    fn rate(&self) -> u32;
    /// Frames to decode before the wanted place after a jump.
    fn preroll(&self) -> u32;
    fn flush(&mut self);
    /// Append the samples of one packet to `out`. A damaged packet gives nothing.
    fn decode(&mut self, packet: &[u8], out: &mut Vec<i16>);
}

const CHANNELS: usize = 2;
/// How much sound is kept waiting in the loudspeaker's queue.
pub const AHEAD_US: i64 = 300_000;
/// Times in the file may be off by this much (Matroska rounds to milliseconds) before silence is added or sound
/// is cut.
const TOLERANCE_US: i64 = 40_000;
/// The longest silence added at once; a larger step in the times is a broken file.
const LONGEST_GAP_US: i64 = 3_600_000_000;

impl Drop for Sound {
    /// What still waits in the speaker is not played: closing a film stops its sound at once.
    fn drop(&mut self) {
        let _ = self.speaker.flush();
    }
}

pub(crate) struct Sound {
    decoder: Box<dyn DecodeSound>,
    speaker: Box<dyn Speaker>,
    pub track: usize,
    rate: u32,
    /// The longer of the container's and the decoder's preroll.
    pub preroll: i64,
    /// Film time of the first frame after a restart.
    origin: i64,
    /// Packets read from the file and not yet decoded.
    packets: VecDeque<Packet>,
    /// Decoded samples the speaker has not taken, from `taken` on.
    pending: Vec<i16>,
    taken: usize,
    /// A sample has been kept since the restart.
    started: bool,
    finished: bool,
    paused: bool,
}

impl Sound {
    /// `preroll` is what the container asks for. The speaker starts paused.
    pub fn new(
        track: usize,
        preroll: i64,
        decoder: Box<dyn DecodeSound>,
        mut speaker: Box<dyn Speaker>,
    ) -> Result<Sound, Lost> {
        let rate = decoder.rate();
        if rate == 0 {
            return Err(Lost);
        }
        speaker.pause()?;
        let preroll = preroll.max(i64::from(decoder.preroll()) * 1_000_000 / i64::from(rate));
        Ok(Sound {
            decoder,
            speaker,
            track,
            rate,
            preroll,
            origin: 0,
            packets: VecDeque::new(),
            pending: Vec::new(),
            taken: 0,
            started: false,
            finished: false,
            paused: true,
        })
    }

    fn micros(&self, frames: u64) -> i64 {
        (i128::from(frames) * 1_000_000 / i128::from(self.rate)) as i64
    }

    fn frames(&self, micros: i64) -> i64 {
        (i128::from(micros) * i128::from(self.rate) / 1_000_000) as i64
    }

    fn pending_frames(&self) -> u64 {
        ((self.pending.len() - self.taken) / CHANNELS) as u64
    }

    /// Film time up to which the speaker and the samples at hand reach.
    pub fn end(&self) -> i64 {
        self.origin.saturating_add(self.micros(self.speaker.written() + self.pending_frames()))
    }

    /// Start again at this film time: after a jump. What was read before is forgotten.
    pub fn restart(&mut self, origin: i64) -> Result<(), Lost> {
        self.origin = origin;
        self.packets.clear();
        self.pending.clear();
        self.taken = 0;
        self.started = false;
        self.finished = false;
        self.decoder.flush();
        self.speaker.flush()
    }

    pub fn push(&mut self, packet: Packet) {
        self.packets.push_back(packet);
    }

    pub fn has_packets(&self) -> bool {
        !self.packets.is_empty()
    }

    pub fn play(&mut self) -> Result<(), Lost> {
        self.paused = false;
        self.speaker.resume()
    }

    pub fn pause(&mut self) -> Result<(), Lost> {
        self.paused = true;
        self.speaker.pause()
    }

    pub fn set_volume(&mut self, percent: u8) -> Result<(), Lost> {
        self.speaker.set_volume(percent)
    }

    pub fn underruns(&self) -> u32 {
        self.speaker.underruns()
    }

    pub(crate) fn silent(&self) -> bool {
        self.speaker.silent()
    }

    /// Film time that is being heard, and whether anything was heard since the restart; before that the time is the
    /// origin, where the film waits. `None` when all sound has been played, so that the system clock takes over.
    pub fn time(&mut self) -> Result<Option<(i64, bool)>, Lost> {
        let heard = self.speaker.heard()?;
        if self.finished && heard.queued == 0 {
            return Ok(None);
        }
        Ok(Some((self.origin.saturating_add(self.micros(heard.frames)), heard.frames > 0)))
    }

    /// Whether enough sound waits, or there is no more.
    pub fn satisfied(&mut self) -> Result<bool, Lost> {
        if self.finished {
            return Ok(true);
        }
        // a speaker that took only a part is full
        if self.pending_frames() > 0 && !self.drain()? {
            return Ok(true);
        }
        let queued = self.speaker.heard()?.queued;
        Ok(self.micros(queued + self.pending_frames()) >= AHEAD_US)
    }

    /// Microseconds until more sound is wanted.
    pub fn spare_time(&mut self) -> Result<i64, Lost> {
        let queued = self.speaker.heard()?.queued;
        Ok((self.micros(queued) - AHEAD_US / 2).max(0))
    }

    /// Hand waiting samples to the speaker. False when it is full.
    fn drain(&mut self) -> Result<bool, Lost> {
        while self.taken < self.pending.len() {
            let frames = self.speaker.write(&self.pending[self.taken..])?;
            if frames == 0 {
                return Ok(false);
            }
            self.taken += frames * CHANNELS;
        }
        self.pending.clear();
        self.taken = 0;
        Ok(true)
    }

    /// Decode from the packets at hand until enough sound waits.
    pub fn feed(&mut self) -> Result<(), Lost> {
        while !self.satisfied()? {
            let Some(packet) = self.packets.pop_front() else {
                break;
            };
            self.decode(&packet)?;
            self.drain()?;
        }
        Ok(())
    }

    /// One packet into `pending`, which is empty, at its place.
    fn decode(&mut self, packet: &Packet) -> Result<(), Lost> {
        self.decoder.decode(&packet.data, &mut self.pending);
        let end = self.frames(packet.trim_end.max(0)).max(0) as usize * CHANNELS;
        self.pending.truncate(self.pending.len().saturating_sub(end));
        if self.pending.is_empty() {
            return Ok(());
        }
        let at = self.frames(packet.time.saturating_sub(self.origin));
        let written = self.speaker.written() as i64;
        let off = at.saturating_sub(written);
        let tolerance = if self.started { self.frames(TOLERANCE_US) } else { 0 };
        if off > tolerance {
            let gap = off.min(self.frames(LONGEST_GAP_US));
            self.speaker.silence(gap as u64)?;
        } else if off < -tolerance {
            let early = (off.unsigned_abs() as usize).saturating_mul(CHANNELS);
            self.taken = early.min(self.pending.len());
        }
        if self.taken >= self.pending.len() {
            self.pending.clear();
            self.taken = 0;
        } else {
            self.started = true;
        }
        Ok(())
    }

    /// Fill with silence up to this film time: the file has gone on and has no sound for it.
    pub fn silence_until(&mut self, time: i64) -> Result<(), Lost> {
        if self.pending_frames() > 0 || self.has_packets() {
            return Ok(());
        }
        let gap = self.frames(time.saturating_sub(self.end()).min(LONGEST_GAP_US));
        if gap > 0 {
            self.speaker.silence(gap as u64)?;
        }
        Ok(())
    }

    /// The file has been read to its end. Once everything is handed over, the speaker plays it out.
    pub fn finish(&mut self) {
        if self.packets.is_empty() && self.pending_frames() == 0 && !self.finished {
            self.finished = true;
            self.speaker.finish();
        }
    }
}
