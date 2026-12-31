//! Playing one film. There are no threads: the program calls `step` while it has time, which decodes one packet, and
//! `update` before it draws, which picks the picture for the time that it gives (`real`, microseconds of any clock
//! that only goes forward).
//!
//! The clock never waits for the decoder. Pictures that are ready too late are dropped; when the decoder is a second
//! behind, everything up to the next key frame is left out. Only a file without a key frame in reach plays slower.
//!
//! With sound (`add_sound`, `feed`) what is heard is the time of the film. Packets of the pictures that are read on
//! the way to the sound wait in a queue, and a slow picture never holds the sound back.

use crate::frames::{size_of, Frame};
use crate::sound::{DecodeSound, Lost, Sound, Speaker};
use crate::subtitles::Subtitles;
use alloc::boxed::Box;
use alloc::collections::VecDeque;
use alloc::vec::Vec;
use c3container::{Codec, Error, Kind, Packet, Reader, Source, Track, VideoInfo};
use c3video::{choose, Clock, Picture};

/// Why a packet gave no picture.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Trouble {
    Damaged,
    TooLarge,
    NoMemory,
    /// The decoder itself is lost (a decoder program that ended or stopped answering): no packet will give a picture
    /// again, so the film stops where it is.
    Gone,
}

/// A video decoder: for every packet `send`, then `next` until it returns `None`.
pub trait Decode {
    /// One packet, whole and in the order of the file.
    fn send(&mut self, packet: &[u8], time: i64) -> Result<(), Trouble>;
    /// The next finished picture, in the order they are shown, with the time of its packet.
    fn next(&mut self) -> Result<Option<(i64, Picture<'_>)>, Trouble>;
    /// Forget everything before a jump; a key frame follows.
    fn flush(&mut self);
    /// The file is at its end: make the pictures that are still held back ready for `next`. A decoder that holds
    /// none back has nothing to do.
    fn end(&mut self) -> Result<(), Trouble> {
        Ok(())
    }
}

/// Why a file cannot be played.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Refusal {
    /// Not a video, not a format that is read, or damaged.
    Unsupported,
    /// There is no decoder for this codec.
    NoDecoder(Codec),
}

/// Most pictures decoded ahead, and most memory for them. One is allowed whatever its size.
const AHEAD: usize = 8;
const AHEAD_BYTES: usize = 48 << 20;
/// A picture may be shown this much before its time: half of a screen update.
const EARLY: i64 = 8_000;
/// How far the decoder may fall behind before it goes on at the next key frame.
const BEHIND: i64 = 1_000_000;
/// Longest time to decode towards the target of a jump, before playing from wherever that got to.
const SEEK_LIMIT: i64 = 1_500_000;
/// Most packets read in one step without decoding any.
const PACKETS: usize = 64;
/// Most packets read in one call of `feed`; the rest is done in the next.
const FEED_PACKETS: usize = 256;
/// Most packets of the pictures kept to reach the sound that comes after them in the file, and their bytes.
const QUEUE_PACKETS: usize = 2_000;
const QUEUE_BYTES: usize = 64 << 20;
/// The file may hold the sound of a moment this far behind its picture; beyond that there is none.
const GAP: i64 = 1_000_000;
/// With sound `feed` is wanted at least this often while the film plays, to read the speaker.
const SOUND_DUE: i64 = 50_000;
/// How long after the film's end the sound may still take to be played out before the film stops without it.
const END_GRACE: i64 = 500_000;

/// A jump whose picture is not there yet.
struct Seek {
    target: i64,
    /// Show the picture at the target; otherwise the key frame before it, which is quick.
    exact: bool,
    since: i64,
}

pub struct Player<S, D> {
    reader: Reader<S>,
    decoder: D,
    track: usize,
    info: VideoInfo,
    pub subtitles: Subtitles,
    duration: i64,
    clock: Clock,
    playing: bool,
    seek: Option<Seek>,
    ready: VecDeque<Frame>,
    spare: Vec<Frame>,
    shown: Option<Frame>,
    sound: Option<Sound>,
    /// Packets of the pictures that were read and are not decoded yet, with the bytes they hold.
    queue: VecDeque<Packet>,
    queued_bytes: usize,
    spare_packets: Vec<Packet>,
    /// The time of the newest picture packet read.
    read_to: i64,
    /// The file was read to its end, or the rest cannot be.
    read_done: bool,
    /// Microseconds until `feed` is wanted again.
    sound_due: i64,
    /// Every picture was decoded.
    done: bool,
    /// The decoder was asked for what it held back at the end.
    drained: bool,
    /// Once every picture was shown: the latest time, by the system clock, at which the film ends.
    end_due: Option<i64>,
    /// Play begins again at the start.
    ended: bool,
    /// Time of the newest picture, and the end of the last packet.
    newest: i64,
    end: i64,
    /// Leaving out pictures up to the next key frame; not again before `patient_until`.
    skipping: bool,
    patient_until: i64,
    /// Pictures shown and pictures left out because they were late.
    pub shown_count: u32,
    pub dropped_count: u32,
}

impl<S: Source, D: Decode> Player<S, D> {
    /// Open a file. `decoder` makes the decoder for the picture track, or gives `None` when there is none. The film stands at
    /// its start, paused, without a picture yet: call `step` until `is_ready`.
    pub fn open(source: S, decoder: impl FnOnce(&Track) -> Option<D>) -> Result<Player<S, D>, Refusal> {
        let mut reader = Reader::open(source).map_err(|_| Refusal::Unsupported)?;
        let tracks = reader.tracks();
        let video = |i: &usize| matches!(tracks[*i].kind, Kind::Video(_));
        let all = 0..tracks.len();
        let track = all.clone().filter(video).find(|&i| tracks[i].default).or_else(|| all.clone().find(video));
        let track = track.ok_or(Refusal::Unsupported)?;
        let Kind::Video(info) = tracks[track].kind else {
            return Err(Refusal::Unsupported);
        };
        let codec = tracks[track].codec;
        if tracks[track].encrypted || codec == Codec::Unknown {
            return Err(Refusal::Unsupported);
        }
        let decoder = decoder(&tracks[track]).ok_or(Refusal::NoDecoder(codec))?;
        let subtitles = Subtitles::new(tracks);
        for i in all {
            reader.enable(i, i == track || subtitles.wants(i));
        }
        let duration = reader.duration().or_else(|| reader.measure_duration().ok()).unwrap_or(0).max(0);
        Ok(Player {
            reader,
            decoder,
            track,
            info,
            subtitles,
            duration,
            clock: Clock::default(),
            playing: false,
            seek: Some(Seek { target: 0, exact: true, since: 0 }),
            ready: VecDeque::new(),
            spare: Vec::new(),
            shown: None,
            sound: None,
            queue: VecDeque::new(),
            queued_bytes: 0,
            spare_packets: Vec::new(),
            read_to: i64::MIN,
            read_done: false,
            sound_due: 0,
            done: false,
            drained: false,
            end_due: None,
            ended: false,
            newest: i64::MIN,
            end: 0,
            skipping: false,
            patient_until: i64::MIN,
            shown_count: 0,
            dropped_count: 0,
        })
    }

    /// Give the film its sound, before the first `step`. `open` gets the track to play and makes its decoder and the
    /// speaker for it, or `None`; then, and for a film without a sound track, the film is played without.
    pub fn add_sound(&mut self, open: impl FnOnce(&Track) -> Option<(Box<dyn DecodeSound>, Box<dyn Speaker>)>) {
        let tracks = self.reader.tracks();
        let usable = |i: &usize| {
            let t = &tracks[*i];
            matches!(t.kind, Kind::Audio(_)) && !t.encrypted && t.codec != Codec::Unknown
        };
        let all = 0..tracks.len();
        let chosen = all.clone().filter(usable).find(|&i| tracks[i].default).or_else(|| all.clone().find(usable));
        let Some(i) = chosen else { return };
        let Some((decoder, speaker)) = open(&tracks[i]) else {
            return;
        };
        if let Ok(sound) = Sound::new(i, tracks[i].preroll, decoder, speaker) {
            self.reader.enable(i, true);
            self.sound = Some(sound);
        }
    }

    /// The film has sound and none of it comes out.
    pub fn silent(&self) -> bool {
        self.sound.as_ref().is_some_and(|s| s.silent())
    }

    pub fn has_sound(&self) -> bool {
        self.sound.is_some()
    }

    /// Volume of the film's sound, 0 to 100.
    pub fn set_volume(&mut self, percent: u8) {
        self.on_sound(|s| s.set_volume(percent));
    }

    /// How often the sound ran out before its end.
    pub fn underruns(&self) -> u32 {
        self.sound.as_ref().map_or(0, Sound::underruns)
    }

    /// Run a call on the sound. A speaker that fails is given up, and the film goes on by the system clock.
    fn on_sound<T>(&mut self, call: impl FnOnce(&mut Sound) -> Result<T, Lost>) -> Option<T> {
        let result = call(self.sound.as_mut()?);
        if result.is_err() {
            self.sound = None;
            self.sound_due = 0;
        }
        result.ok()
    }

    /// Keep sound waiting in the speaker. Call it before and between the calls of `step`. True when there is more
    /// to do right away.
    pub fn feed(&mut self) -> bool {
        // while the slider is dragged there is nothing to hear
        if self.sound.is_none() || self.seek.as_ref().is_some_and(|s| !s.exact) {
            return false;
        }
        let mut more = true;
        for _ in 0..FEED_PACKETS {
            let full = self.queue.len() >= QUEUE_PACKETS || self.queued_bytes >= QUEUE_BYTES;
            let read_done = self.read_done;
            let wanted = self.on_sound(|s| {
                s.feed()?;
                if s.satisfied()? || s.has_packets() {
                    return Ok(false);
                }
                if read_done {
                    s.finish();
                }
                Ok(!read_done)
            });
            if wanted != Some(true) || full {
                more = false;
                break;
            }
            self.read_one();
            let read_to = self.read_to;
            if read_to.saturating_sub(GAP) > self.sound.as_ref().map_or(i64::MAX, Sound::end) {
                self.on_sound(|s| s.silence_until(read_to - GAP));
            }
        }
        self.sound_due = self.on_sound(|s| s.spare_time()).unwrap_or(0).min(SOUND_DUE);
        more
    }

    /// Read one packet of the file and put it where it belongs.
    fn read_one(&mut self) {
        let mut packet = self.spare_packets.pop().unwrap_or_default();
        match self.reader.read(&mut packet) {
            Ok(true) => {}
            Ok(false) | Err(Error::Io(_) | Error::Malformed | Error::TooLarge | Error::Truncated) => {
                self.read_done = true;
                return;
            }
            Err(Error::Unsupported) => return,
        }
        if packet.track == self.track {
            self.end = self.end.max(packet.time.saturating_add(packet.duration));
            self.read_to = self.read_to.max(packet.time);
            self.queued_bytes += packet.data.len();
            self.queue.push_back(packet);
            return;
        }
        match &mut self.sound {
            Some(sound) if sound.track == packet.track => sound.push(packet),
            _ => {
                self.subtitles.add(&packet);
                self.spare_packets.push(packet);
            }
        }
    }

    fn take_queued(&mut self) -> Option<Packet> {
        let packet = self.queue.pop_front()?;
        self.queued_bytes -= packet.data.len();
        Some(packet)
    }

    /// With sound the film cannot play slower. When the decoder is behind, it goes on at a later key frame, if one
    /// that is due soon was already read.
    fn skip_to_key(&mut self, now: i64) {
        let soon = |p: &Packet| p.key && p.time > self.newest && p.time <= now.saturating_add(BEHIND);
        let Some(at) = self.queue.iter().rposition(soon) else {
            return;
        };
        for _ in 0..at {
            if let Some(packet) = self.take_queued() {
                self.spare_packets.push(packet);
                self.dropped_count += 1;
            }
        }
        self.decoder.flush();
    }

    /// Size at which the film is shown, after turning.
    pub fn size(&self) -> (u32, u32) {
        let (w, h) = (self.info.display_width.max(1), self.info.display_height.max(1));
        if matches!(self.info.rotation, 90 | 270) {
            (h, w)
        } else {
            (w, h)
        }
    }

    /// Clockwise turn for `c3video::Converter`.
    pub fn rotation(&self) -> u16 {
        self.info.rotation
    }

    /// The length, as far as it is known.
    pub fn duration(&self) -> i64 {
        self.duration.max(self.end)
    }

    /// Where the film is. During a jump, where it goes.
    pub fn position(&self, real: i64) -> i64 {
        let at = self.seek.as_ref().map_or_else(|| self.clock.now(real), |s| s.target);
        at.clamp(0, self.duration())
    }

    pub fn is_playing(&self) -> bool {
        self.playing
    }

    pub fn is_seeking(&self) -> bool {
        self.seek.is_some()
    }

    /// Whether the first picture is there, or will never be (`frame` is `None` after `update` then).
    pub fn is_ready(&self) -> bool {
        self.shown.is_some() || self.done || self.seek_is_over(i64::MIN)
    }

    /// The picture to show.
    pub fn frame(&self) -> Option<&Frame> {
        self.shown.as_ref()
    }

    pub fn play(&mut self, real: i64) {
        if self.playing {
            return;
        }
        if self.ended {
            self.seek(0, true, real);
        }
        self.playing = true;
        if self.seek.is_none() {
            self.clock.start(real);
            self.on_sound(Sound::play);
        }
    }

    pub fn pause(&mut self, real: i64) {
        self.playing = false;
        self.end_due = None;
        self.clock.stop(real);
        self.on_sound(Sound::pause);
    }

    /// Jump. `exact` shows the picture at `target`, otherwise the key frame before it (while the slider is dragged).
    pub fn seek(&mut self, target: i64, exact: bool, real: i64) {
        let target = target.clamp(0, self.duration());
        self.clock.stop(real);
        self.seek = Some(Seek { target, exact, since: real });
        self.ended = false;
        self.skipping = false;
        self.newest = i64::MIN;
        self.spare.extend(self.ready.drain(..));
        self.decoder.flush();
        self.end_due = None;
        self.queue.clear();
        self.queued_bytes = 0;
        self.read_to = i64::MIN;
        // the sound needs some packets before the target to be right
        let preroll = self.sound.as_ref().map_or(0, |s| if exact { s.preroll } else { 0 });
        self.on_sound(|s| {
            s.pause()?;
            s.restart(target)
        });
        self.drained = false;
        self.done = self.reader.seek(target.saturating_sub(preroll).max(0)).is_err();
        self.read_done = self.done;
    }

    /// Whether a picture waits to be shown.
    pub fn has_next(&self) -> bool {
        !self.ready.is_empty()
    }

    /// Whether `step` has something to do.
    pub fn wants_step(&self) -> bool {
        !self.done && (self.seek.is_some() || self.ready.len() < self.room())
    }

    /// How many pictures may wait.
    fn room(&self) -> usize {
        let size = self.ready.front().map_or(0, |f| size_of(&f.picture()));
        AHEAD_BYTES.checked_div(size).unwrap_or(AHEAD).clamp(1, AHEAD)
    }

    /// Decode one packet of the film.
    pub fn step(&mut self, real: i64) {
        if !self.wants_step() {
            return;
        }
        let now = self.clock.now(real);
        if self.playing && self.seek.is_none() && self.newest != i64::MIN && real >= self.patient_until {
            if self.sound.is_none() {
                self.skipping |= self.newest.saturating_add(BEHIND) < now;
            } else if self.newest.saturating_add(BEHIND) < now {
                self.skip_to_key(now);
            }
        }
        for _ in 0..PACKETS {
            let Some(packet) = self.take_queued() else {
                if self.read_done {
                    if !self.drained && self.decoder.end().is_ok() {
                        self.drained = true;
                        self.take_pictures();
                    }
                    self.done = true;
                    return;
                }
                self.read_one();
                continue;
            };
            if self.skipping {
                if !packet.key {
                    self.dropped_count += 1;
                    let far = packet.time > now.saturating_add(BEHIND);
                    self.spare_packets.push(packet);
                    if far {
                        // no key frame in reach: go back and play slower instead of showing nothing
                        self.patient_until = real.saturating_add(10 * BEHIND);
                        self.seek(self.newest, true, real);
                        return;
                    }
                    continue;
                }
                self.decoder.flush();
                self.skipping = false;
            }
            self.decode(&packet);
            self.spare_packets.push(packet);
            return;
        }
    }

    fn decode(&mut self, packet: &Packet) {
        // a damaged packet costs its picture; the film goes on
        match self.decoder.send(&packet.data, packet.time) {
            Ok(()) => self.take_pictures(),
            Err(Trouble::Gone) => self.stop_reading(),
            Err(_) => {}
        }
    }

    /// Nothing more will be decoded.
    fn stop_reading(&mut self) {
        self.queue.clear();
        self.queued_bytes = 0;
        self.read_done = true;
        self.drained = true;
    }

    fn take_pictures(&mut self) {
        for _ in 0..PACKETS {
            match self.decoder.next() {
                Ok(Some((time, picture))) => {
                    self.newest = self.newest.max(time);
                    // on the way to the target of a jump only the last picture before it counts
                    if self.seek.as_ref().is_some_and(|s| s.exact && time <= s.target) {
                        self.spare.extend(self.ready.drain(..));
                    }
                    let mut frame = self.spare.pop().unwrap_or_default();
                    if frame.store(time, &picture).is_ok() {
                        self.ready.push_back(frame);
                    } else {
                        // give back what waits to be used again; the picture is lost
                        self.spare.clear();
                    }
                }
                Ok(None) => return,
                Err(Trouble::Gone) => return self.stop_reading(),
                Err(_) => {}
            }
        }
    }

    fn seek_is_over(&self, real: i64) -> bool {
        let Some(s) = &self.seek else { return true };
        let there = self.ready.back().is_some_and(|f| !s.exact || f.time > s.target);
        there || self.done || (!self.ready.is_empty() && real.saturating_sub(s.since) > SEEK_LIMIT && s.since != 0)
    }

    fn show_next(&mut self) {
        if let Some(next) = self.ready.pop_front() {
            self.spare.extend(self.shown.replace(next));
            self.shown_count += 1;
        }
    }

    /// Go to the picture for this time. True when it is another one than before.
    pub fn update(&mut self, real: i64) -> bool {
        if self.seek.is_some() {
            return self.seek_is_over(real) && self.arrive(real);
        }
        if !self.playing {
            return false;
        }
        let sounding = self.follow_sound(real);
        let now = self.clock.now(real);
        let choice = choose(self.ready.iter().map(|f| f.time), now, EARLY);
        for _ in 0..choice.late {
            self.spare.extend(self.ready.pop_front());
            self.dropped_count += 1;
        }
        if choice.show {
            self.show_next();
        }
        let over = self.done && self.ready.is_empty();
        // a speaker that does not say that it has played everything must not keep the film from ending
        if over && self.end_due.is_none() {
            self.end_due = Some(real.saturating_add(self.duration().saturating_sub(now).max(0) + END_GRACE));
        }
        let overdue = self.end_due.is_some_and(|due| real >= due);
        if over && (overdue || !sounding && now >= self.duration()) {
            self.pause(real);
            self.clock.set(self.duration(), real);
            self.ended = true;
        }
        choice.show
    }

    /// Set the clock by what is heard. False when there is no sound any more.
    fn follow_sound(&mut self, real: i64) -> bool {
        match self.on_sound(Sound::time).flatten() {
            // the pictures wait for the first sound
            Some((time, false)) => self.clock.set(time, real),
            Some((time, true)) => self.clock.follow(time, real),
            None => return false,
        }
        true
    }

    /// The end of a jump.
    fn arrive(&mut self, real: i64) -> bool {
        let Some(s) = self.seek.take() else {
            return false;
        };
        while self.ready.get(1).is_some_and(|f| f.time <= s.target) {
            self.spare.extend(self.ready.pop_front());
        }
        let first = self.ready.front().map_or(s.target, |f| f.time);
        let reached = self.done || self.ready.back().is_some_and(|f| f.time > s.target);
        let at = if s.exact && reached { s.target } else { first.max(0) };
        self.clock.set(at, real);
        if at != s.target {
            self.on_sound(|sound| sound.restart(at));
        }
        if self.playing {
            self.clock.start(real);
            self.on_sound(Sound::play);
        }
        let new = !self.ready.is_empty();
        self.show_next();
        new
    }

    /// Microseconds until `update` or the subtitles have something new; `None` while nothing changes on its own.
    pub fn wait(&self, real: i64) -> Option<i64> {
        if self.seek.is_some() {
            return Some(0);
        }
        if !self.playing {
            return None;
        }
        let now = self.clock.now(real);
        let picture = self.ready.front().map(|f| f.time - EARLY);
        let end = if self.done { Some(self.duration()) } else { None };
        let next = picture.or(end).into_iter().chain(self.subtitles.next_change(now)).min();
        // without a picture the decoder is late: look again soon
        let wait = next.map_or(EARLY, |t| (t - now).max(0));
        Some(if self.sound.is_some() { wait.min(self.sound_due).max(5_000) } else { wait })
    }
}
