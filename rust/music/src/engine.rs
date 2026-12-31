//! Playback without a thread and without a window: decodes a little ahead into a sound stream that never makes
//! the caller wait. Call [`Engine::pump`] again after the time it returns.
//!
//! The sound goes through `c3audio::output::Output`, which holds up to 0.68 s. The next song is opened when the current one is
//! decoded to its end, and its samples follow in the same stream when the rate is the same: no gap. Another rate
//! needs a new stream, which is opened after the old one has played out. Files above 48 kHz are brought down by
//! an integer factor.

use alloc::collections::VecDeque;
use alloc::vec::Vec;

use songfile::Song;

use c3audio::output::Output;
use c3audio::{Error, Format, Sink};
use meokit::sys;

/// The most time one `pump` spends decoding, so that a window stays responsive.
const DECODE_MS: u32 = 40;
/// When to call `pump` again: with room left in the buffer, and with the buffer full.
const WAIT_HUNGRY_MS: u32 = 10;
const WAIT_FULL_MS: u32 = 120;
const MAX_RATE: u32 = 48000;

/// Where the engine gets the song that follows the one that is heard.
pub trait Feed {
    /// The song to play after the audible one, with the caller's number for it; `None` when playback ends there.
    fn following(&mut self) -> Option<(u32, Song)>;
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Event {
    /// The song with this number is now heard: the one the feed gave.
    Began(u32),
    /// The song with this number stopped because its data could not be decoded.
    Broken(u32),
    /// Everything has been heard; the engine is stopped.
    Finished,
}

struct Track {
    token: u32,
    song: Song,
    /// Output frames per second, and how many frames of the file make one of them.
    rate: u32,
    step: u32,
    /// Where in the stream the track's first sample lies, and which output frame of the song that was.
    start: u64,
    base: u64,
    decoded: bool,
}

impl Track {
    fn new(token: u32, song: Song) -> Track {
        let rate = song.info().rate.max(1);
        let step = rate.div_ceil(MAX_RATE);
        Track { token, song, rate: rate / step, step, start: 0, base: 0, decoded: false }
    }

    fn duration_ms(&self) -> u64 {
        self.song.info().duration_ms().unwrap_or(0)
    }
}

pub struct Engine {
    output: Option<Output>,
    /// The audible track, and after it the one that is being decoded ahead.
    tracks: VecDeque<Track>,
    /// A decoded-ahead track of another rate, which waits for the stream to play out.
    waiting: Option<Track>,
    pcm: Vec<i16>,
    sent: usize,
    /// Frames heard since the stream was opened or flushed; places in the tracks count the same way.
    heard: u64,
    paused: bool,
    volume: u8,
    /// Underruns of the streams that are closed.
    gaps: u32,
}

impl Engine {
    pub fn new() -> Engine {
        Engine {
            output: None,
            tracks: VecDeque::new(),
            waiting: None,
            pcm: Vec::new(),
            sent: 0,
            heard: 0,
            paused: false,
            volume: 100,
            gaps: 0,
        }
    }

    pub fn is_active(&self) -> bool {
        !self.tracks.is_empty()
    }

    pub fn is_playing(&self) -> bool {
        self.is_active() && !self.paused
    }

    /// The song goes on, but nothing comes out: no sound device, or one that takes nothing.
    pub fn silent(&self) -> bool {
        self.is_active() && self.output.as_ref().and_then(|o| o.sink()).is_some_and(|s| s != Sink::Heard)
    }

    /// The caller's number for the song that is heard.
    pub fn token(&self) -> Option<u32> {
        self.tracks.front().map(|t| t.token)
    }

    /// Place and length of the audible song, in milliseconds.
    pub fn position_ms(&self) -> (u64, u64) {
        match self.tracks.front() {
            Some(t) => {
                let frames = t.base + self.heard.saturating_sub(t.start);
                let ms = frames * 1000 / u64::from(t.rate);
                let length = t.duration_ms();
                (if length == 0 { ms } else { ms.min(length) }, length)
            }
            None => (0, 0),
        }
    }

    /// How often the sound ran dry in the middle of playing.
    pub fn gaps(&self) -> u32 {
        self.gaps + self.output.as_ref().map_or(0, |o| o.underruns())
    }

    /// Stops what plays and starts this song at `from_ms`. Fails when there is no sound.
    pub fn play(&mut self, token: u32, song: Song, from_ms: u64) -> Result<(), Error> {
        let mut track = Track::new(token, song);
        self.open_stream(track.rate)?;
        self.tracks.clear();
        self.waiting = None;
        self.restart();
        track.start = 0;
        self.tracks.push_back(track);
        self.paused = false;
        if from_ms > 0 {
            self.seek(from_ms);
        }
        if let Some(o) = &mut self.output {
            let _ = o.resume();
        }
        Ok(())
    }

    /// Drops what is buffered and not yet heard.
    fn restart(&mut self) {
        self.pcm.clear();
        self.sent = 0;
        self.heard = 0;
        if let Some(o) = &mut self.output {
            let _ = o.flush();
        }
    }

    fn open_stream(&mut self, rate: u32) -> Result<(), Error> {
        if self.output.as_ref().is_some_and(|o| o.format().rate == rate) {
            return Ok(());
        }
        // the same descriptor and stream where one is open: streams are few
        let format = Format { rate, channels: 2 };
        self.gaps = self.gaps();
        let device = self.output.take().and_then(|o| o.into_device().ok());
        let mut output = match device {
            Some(device) => Output::with_device(device, format).or_else(|_| Output::open(format))?,
            None => Output::open(format)?,
        };
        let _ = output.set_volume(self.volume);
        self.heard = 0;
        self.output = Some(output);
        Ok(())
    }

    fn close_stream(&mut self) {
        self.gaps = self.gaps();
        self.output = None;
    }

    pub fn pause(&mut self) {
        if let Some(o) = &mut self.output {
            self.paused = o.pause().is_ok();
        }
    }

    pub fn resume(&mut self) {
        if let Some(o) = &mut self.output {
            self.paused = o.resume().is_err();
        }
    }

    pub fn set_volume(&mut self, percent: u8) {
        self.volume = percent.min(100);
        if let Some(o) = &mut self.output {
            let _ = o.set_volume(self.volume);
        }
    }

    pub fn stop(&mut self) {
        self.restart();
        self.close_stream();
        self.tracks.clear();
        self.waiting = None;
        self.paused = false;
    }

    /// Jumps inside the audible song. The song that was decoded ahead is dropped and asked for again.
    pub fn seek(&mut self, ms: u64) {
        self.tracks.truncate(1);
        self.waiting = None;
        self.restart();
        if let Some(t) = self.tracks.front_mut() {
            let frame = ms * u64::from(t.rate) / 1000;
            let target = frame * u64::from(t.step);
            if t.song.seek(target).is_ok() {
                t.base = frame;
                t.start = 0;
                t.decoded = false;
            }
        }
    }

    /// Writes what fits into the stream and reports what has happened. Returns when to call again, `None` when
    /// there is nothing to do until the caller does something.
    pub fn pump(&mut self, feed: &mut impl Feed, events: &mut Vec<Event>) -> Option<u32> {
        if !self.is_playing() {
            return None;
        }
        self.look(events);
        let wait = self.fill(feed, events);
        if self.tracks.is_empty() {
            self.close_stream();
            events.push(Event::Finished);
            return None;
        }
        Some(wait)
    }

    /// Asks the stream where it is, and moves on to the next track when it is heard.
    fn look(&mut self, events: &mut Vec<Event>) {
        let Some(o) = &mut self.output else { return };
        let Ok(clock) = o.clock() else {
            self.tracks.clear(); // the device is gone
            return;
        };
        self.heard = clock.frames;
        while self.tracks.len() > 1 && self.heard >= self.tracks[1].start {
            self.tracks.pop_front();
            events.push(Event::Began(self.tracks[0].token));
        }
    }

    fn fill(&mut self, feed: &mut impl Feed, events: &mut Vec<Event>) -> u32 {
        let begun = sys::now_ms();
        loop {
            if self.sent < self.pcm.len() {
                let Some(o) = &mut self.output else { return WAIT_FULL_MS };
                match o.write(&self.pcm[self.sent..]) {
                    Ok(0) => return WAIT_FULL_MS,
                    Ok(frames) => self.sent += frames * 2,
                    Err(_) => {
                        self.tracks.clear(); // the device is gone
                        return WAIT_FULL_MS;
                    }
                }
                continue;
            }
            if sys::now_ms().wrapping_sub(begun) >= DECODE_MS {
                return WAIT_HUNGRY_MS;
            }
            match self.tracks.back_mut() {
                Some(t) if !t.decoded => {
                    self.pcm.clear();
                    self.sent = 0;
                    match t.song.next_chunk() {
                        Ok(Some(chunk)) => decimate(chunk.samples, t.step as usize, &mut self.pcm),
                        Ok(None) => t.decoded = true,
                        Err(_) => {
                            t.decoded = true;
                            events.push(Event::Broken(t.token));
                        }
                    }
                }
                _ => {
                    if !self.follow(feed, events) {
                        return WAIT_FULL_MS.min(40);
                    }
                }
            }
        }
    }

    /// The last track is decoded to its end. Returns true when there is more to decode.
    fn follow(&mut self, feed: &mut impl Feed, events: &mut Vec<Event>) -> bool {
        // The caller learns of a new audible song only when this pump returns: until then the feed still answers
        // for the song before it.
        if events.iter().any(|e| matches!(e, Event::Began(_))) {
            return false;
        }
        // one song ahead at most: the feed answers for the audible song
        if self.tracks.len() == 1 && self.waiting.is_none() {
            if let Some((token, song)) = feed.following() {
                let track = Track::new(token, song);
                match &self.output {
                    Some(o) if o.format().rate == track.rate => {
                        let start = o.written();
                        self.tracks.push_back(Track { start, ..track });
                        return true;
                    }
                    _ => self.waiting = Some(track),
                }
            }
        }
        let played_out = match &mut self.output {
            Some(o) => {
                o.finish();
                o.done().unwrap_or(true)
            }
            None => true,
        };
        if !played_out {
            return false;
        }
        let Some(track) = self.waiting.take() else {
            self.tracks.clear();
            return false;
        };
        if self.open_stream(track.rate).is_err() {
            self.tracks.clear();
            return false;
        }
        events.push(Event::Began(track.token));
        self.tracks.clear();
        self.tracks.push_back(Track { start: 0, ..track });
        true
    }
}

impl Default for Engine {
    fn default() -> Engine {
        Engine::new()
    }
}

/// Appends interleaved stereo to `out`, every `step` frames made into one (their average).
fn decimate(samples: &[i16], step: usize, out: &mut Vec<i16>) {
    if step <= 1 {
        out.extend_from_slice(samples);
        return;
    }
    for group in samples.chunks(2 * step) {
        let frames = (group.len() / 2).max(1) as i32;
        for side in 0..2 {
            let sum: i32 = group.iter().skip(side).step_by(2).map(|&s| i32::from(s)).sum();
            out.push((sum / frames) as i16);
        }
    }
}
