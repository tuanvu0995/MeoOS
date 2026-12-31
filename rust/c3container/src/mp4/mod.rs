//! MP4 and QuickTime (.mp4, .m4v, .m4a, .mov): the header box "moov" is read into memory, the samples are read
//! one by one from where its tables point. Fragmented files are read the same way, one fragment at a time.
//!
//! Not read: edit lists beyond a delay and one trimmed section, several sample descriptions in one track, and
//! compressed headers ("cmov").

mod boxes;
mod entry;
mod fragment;
mod tables;
mod tags;

pub use tags::Tag;

use crate::media::{from_micros, to_micros, Codec, Kind, Packet, Track};
use crate::source::{be32, be64, Error, Source, Window};
use crate::{primary, MAX_PACKET, MAX_TRACKS};
use alloc::collections::VecDeque;
use alloc::vec::Vec;
use boxes::{boxes, find, find_path};
use core::ops::Range;
use fragment::Defaults;
use tables::{Cursor, Sample, Tables};

/// Largest header read into memory. A ten-hour film needs about 40 MB.
const MAX_HEADER: u64 = 64 << 20;
/// Largest fragment header.
const MAX_FRAGMENT: u64 = 16 << 20;
/// Most top-level boxes looked at, so that a file of empty boxes cannot keep `open` busy.
const MAX_BOXES: usize = 1 << 20;
/// Most fragments remembered.
const MAX_FRAGMENTS: usize = 1 << 18;
/// Most fragments unpacked ahead while looking for the next sample of a track.
const MAX_AHEAD: usize = 16;

/// Whether a file starts like one of this family.
pub(crate) fn probe(head: &[u8; 8]) -> bool {
    matches!(&head[4..], b"ftyp" | b"moov" | b"mdat" | b"free" | b"skip" | b"wide" | b"pnot" | b"moof" | b"styp")
}

struct State {
    enabled: bool,
    scale: u32,
    /// Subtracted from presentation times, in track units: the start of the edit, less any delay.
    shift: i64,
    /// Presentation time where the edit ends, in track units; `i64::MAX` without one.
    end: i64,
    /// Usual duration of a sample, in track units: what a sound decoder makes of a packet whose own duration was
    /// shortened to end the track.
    usual: u32,
    tables: Tables,
    cursor: Cursor,
    /// The next sample from the tables, looked up already.
    ahead: Option<Sample>,
    /// Samples of the fragments read so far.
    queue: VecDeque<Sample>,
    /// Decoding time after the last fragment, for fragments that do not state their own.
    fragment_end: i64,
}

impl State {
    fn peek(&self) -> Option<&Sample> {
        self.ahead.as_ref().or(self.queue.front())
    }
    fn time(&self, units: i64) -> i64 {
        to_micros(units.saturating_sub(self.shift), self.scale)
    }
    fn units(&self, time: i64) -> i64 {
        from_micros(time, self.scale).saturating_add(self.shift)
    }
}

pub(crate) struct Mp4<S> {
    w: Window<S>,
    header: Vec<u8>,
    tracks: Vec<Track>,
    states: Vec<State>,
    duration: Option<i64>,
    defaults: Vec<Defaults>,
    /// File positions of the "moof" boxes.
    fragments: Vec<u64>,
    next_fragment: usize,
    /// For seeking: decoding time at the start of each fragment per track, `i64::MAX` where a track is absent.
    /// Built on the first seek.
    starts: Vec<Vec<i64>>,
}

/// A box in the file: name, position of its body, position after it.
fn file_box<S: Source>(w: &mut Window<S>, at: u64) -> Result<([u8; 4], u64, u64), Error> {
    let mut b = [0u8; 16];
    w.read(at, &mut b[..8])?;
    let kind = [b[4], b[5], b[6], b[7]];
    let (header, size) = match be32(&b, 0).unwrap_or(0) {
        0 => (8, w.len() - at),
        1 => {
            w.read(at, &mut b)?;
            (16, be64(&b, 8).unwrap_or(0))
        }
        n => (8, u64::from(n)),
    };
    if size < header {
        return Err(Error::Malformed);
    }
    Ok((kind, at + header, at.checked_add(size).ok_or(Error::Malformed)?))
}

impl<S: Source> Mp4<S> {
    pub fn open(mut w: Window<S>) -> Result<Self, Error> {
        let mut header = Vec::new();
        let mut fragments = Vec::new();
        let mut at = 0;
        for _ in 0..MAX_BOXES {
            if at >= w.len() {
                break;
            }
            let (kind, body, end) = match file_box(&mut w, at) {
                Ok(b) => b,
                // a cut-off or padded tail does not matter once the header is there
                Err(Error::Truncated | Error::Malformed) if !header.is_empty() => break,
                Err(e) => return Err(e),
            };
            match &kind {
                b"moov" if header.is_empty() => w.read_vec(body, end - body, MAX_HEADER, &mut header)?,
                b"moof" if fragments.len() < MAX_FRAGMENTS => fragments.push(at),
                _ => {}
            }
            at = end;
        }
        if header.is_empty() {
            // a recording that was never finished has its samples but no header
            return Err(Error::Truncated);
        }
        let all = 0..header.len();
        if find(&header, all.clone(), b"cmov").is_some() {
            return Err(Error::Unsupported);
        }
        let mvhd = find(&header, all.clone(), b"mvhd").ok_or(Error::Malformed)?;
        let (movie_scale, movie_length) = scale_and_length(&header[mvhd]).ok_or(Error::Malformed)?;
        let defaults = fragment::defaults(&header, all.clone());
        let mut tracks = Vec::new();
        let mut states = Vec::new();
        let mut length = 0;
        for trak in boxes(&header, all.clone()).filter(|b| &b.kind == b"trak") {
            if tracks.len() == MAX_TRACKS {
                break;
            }
            let Some(track) = entry::track(&header, trak.body.clone()) else { continue };
            let Some(state) = state(&header, trak.body, &track, movie_scale) else { continue };
            length = length.max(state.time(state.tables.end(&header)));
            tracks.push(track);
            states.push(state);
        }
        if tracks.is_empty() {
            return Err(Error::Malformed);
        }
        // a fragmented file may state its whole length in "mehd", and 0 in "mvhd"
        let mehd = find_path(&header, all, &[b"mvex", b"mehd"]).and_then(|r| {
            let b = &header[r];
            if b.first() == Some(&1) { be64(b, 4) } else { be32(b, 4).map(u64::from) }
        });
        let stated = mehd.unwrap_or(0).max(movie_length);
        let duration = match to_micros(i64::try_from(stated).unwrap_or(0), movie_scale) {
            0 if fragments.is_empty() => Some(length),
            0 => None,
            d => Some(d),
        };
        let mut file =
            Mp4 { w, header, tracks, states, duration, defaults, fragments, next_fragment: 0, starts: Vec::new() };
        for i in 0..file.states.len() {
            file.advance(i);
        }
        Ok(file)
    }

    pub fn tracks(&self) -> &[Track] {
        &self.tracks
    }

    pub fn duration(&self) -> Option<i64> {
        self.duration
    }

    pub fn enable(&mut self, track: usize, on: bool) {
        if let Some(s) = self.states.get_mut(track) {
            s.enabled = on && !self.tracks[track].encrypted;
        }
    }

    pub fn measure_duration(&mut self) -> Result<i64, Error> {
        if let Some(d) = self.duration {
            return Ok(d);
        }
        self.index_fragments()?;
        let end = self.states.iter().map(|s| s.time(s.fragment_end)).max().unwrap_or(0).max(0);
        self.duration = Some(end);
        Ok(end)
    }

    /// Look up the next table sample of a track.
    fn advance(&mut self, track: usize) {
        let s = &mut self.states[track];
        s.ahead = s.tables.next(&self.header, &mut s.cursor);
    }

    fn load_fragment(&mut self, index: usize) -> Result<Vec<fragment::TrackRun>, Error> {
        let at = self.fragments[index];
        let (_, body, end) = file_box(&mut self.w, at)?;
        let mut buf = Vec::new();
        self.w.read_vec(body, end - body, MAX_FRAGMENT, &mut buf)?;
        fragment::parse(&buf, at, &self.defaults)
    }

    /// Unpack the next fragment into the queues. False when there is none left.
    fn queue_fragment(&mut self) -> Result<bool, Error> {
        if self.next_fragment >= self.fragments.len() {
            return Ok(false);
        }
        let runs = match self.load_fragment(self.next_fragment) {
            Err(Error::Truncated) => {
                self.next_fragment = self.fragments.len();
                return Ok(false);
            }
            r => r?,
        };
        self.next_fragment += 1;
        self.queue_runs(runs);
        Ok(true)
    }

    fn queue_runs(&mut self, runs: Vec<fragment::TrackRun>) {
        for run in runs {
            let Some(i) = self.tracks.iter().position(|t| t.id == u64::from(run.track)) else { continue };
            let s = &mut self.states[i];
            let base = if run.start.is_some() { 0 } else { s.fragment_end };
            s.fragment_end = run.start.unwrap_or(base).saturating_add(run.length);
            if s.usual == 0 {
                s.usual = run.samples.first().map_or(0, |x| x.duration);
            }
            if s.enabled {
                s.queue.extend(run.samples.iter().map(|x| Sample {
                    dts: x.dts.saturating_add(base),
                    pts: x.pts.saturating_add(base),
                    ..*x
                }));
            }
        }
    }

    pub fn read(&mut self, packet: &mut Packet) -> Result<bool, Error> {
        let mut ahead = 0;
        while self.states.iter().any(|s| s.enabled && s.peek().is_none()) {
            // stop early when one track simply ended before the others
            let have = self.states.iter().any(|s| s.enabled && s.peek().is_some());
            if have && ahead == MAX_AHEAD || !self.queue_fragment()? {
                break;
            }
            ahead += 1;
        }
        let next = (0..self.states.len())
            .filter(|&i| self.states[i].enabled)
            .filter_map(|i| self.states[i].peek().map(|s| (self.states[i].time(s.dts), i, *s)))
            .min_by_key(|&(time, i, _)| (time, i));
        let Some((_, track, sample)) = next else { return Ok(false) };
        match self.w.read_vec(sample.offset, u64::from(sample.size), MAX_PACKET, &mut packet.data) {
            Err(Error::Truncated) => return Ok(false),
            r => r?,
        }
        let s = &mut self.states[track];
        packet.track = track;
        packet.time = s.time(sample.pts);
        packet.duration = to_micros(i64::from(sample.duration), s.scale);
        packet.key = sample.key;
        if s.ahead.is_some() {
            self.advance(track);
        } else {
            s.queue.pop_front();
        }
        packet.trim_end = self.trim(track, &sample);
        Ok(true)
    }

    /// How much sound to drop from the end of a packet, which was taken from its track already.
    fn trim(&self, track: usize, sample: &Sample) -> i64 {
        let s = &self.states[track];
        if !matches!(self.tracks[track].kind, Kind::Audio(_)) {
            return 0;
        }
        let end = sample.pts.saturating_add(i64::from(sample.duration));
        let mut extra = end.saturating_sub(s.end).clamp(0, i64::from(sample.duration));
        // these always decode to whole frames, and the last one is marked as partly filled by a shorter duration
        let whole = matches!(self.tracks[track].codec, Codec::Aac | Codec::Mp3 | Codec::Opus);
        if whole && s.peek().is_none() && self.next_fragment >= self.fragments.len() {
            extra += i64::from(s.usual.saturating_sub(sample.duration));
        }
        to_micros(extra, s.scale)
    }

    /// The tags of a music file. They lie in the header, so nothing is read or copied.
    pub fn tags(&self) -> Vec<Tag<'_>> {
        tags::tags(&self.header)
    }

    /// Read every fragment header once and note where each track starts in it.
    fn index_fragments(&mut self) -> Result<(), Error> {
        if self.starts.len() == self.fragments.len() {
            return Ok(());
        }
        self.starts.clear();
        let mut ends: Vec<i64> = self.states.iter().map(|s| s.tables.end(&self.header)).collect();
        for index in 0..self.fragments.len() {
            let runs = match self.load_fragment(index) {
                Err(Error::Truncated) => {
                    self.fragments.truncate(index);
                    break;
                }
                r => r?,
            };
            let mut starts = alloc::vec![i64::MAX; self.tracks.len()];
            for run in runs {
                let Some(i) = self.tracks.iter().position(|t| t.id == u64::from(run.track)) else { continue };
                let start = run.start.unwrap_or(ends[i]);
                starts[i] = starts[i].min(start);
                ends[i] = start.saturating_add(run.length);
            }
            self.starts.push(starts);
        }
        for (s, end) in self.states.iter_mut().zip(ends) {
            s.fragment_end = end;
        }
        Ok(())
    }

    pub fn seek(&mut self, time: i64) -> Result<i64, Error> {
        let Some(main) = primary(&self.tracks, |i| self.states[i].enabled) else { return Ok(time.max(0)) };
        let units = self.states[main].units(time);
        for s in &mut self.states {
            s.queue.clear();
        }
        self.next_fragment = 0;
        let tables = &self.states[main].tables;
        let in_fragments =
            !self.fragments.is_empty() && (tables.is_empty() || units >= tables.end(&self.header));
        let found = if in_fragments { self.seek_fragments(main, units)? } else { self.seek_tables(main, units) };
        let shown = self.states[main].time(found);
        for i in (0..self.states.len()).filter(|&i| i != main) {
            let units = self.states[i].units(shown);
            if in_fragments {
                self.skip_queue(i, units)?;
            } else {
                self.seek_tables(i, units);
            }
        }
        Ok(shown)
    }

    /// Put a track at its last key frame at or before `units` in the tables; returns when that is shown.
    fn seek_tables(&mut self, track: usize, units: i64) -> i64 {
        let s = &mut self.states[track];
        s.fragment_end = s.tables.end(&self.header);
        s.cursor = s.tables.seek(&self.header, units).unwrap_or_default();
        self.advance(track);
        self.states[track].ahead.map_or(units, |x| x.pts)
    }

    fn seek_fragments(&mut self, main: usize, units: i64) -> Result<i64, Error> {
        self.index_fragments()?;
        for s in &mut self.states {
            s.ahead = None;
        }
        let first = self.starts.iter().position(|s| s[main] != i64::MAX).unwrap_or(0);
        let mut index = self.starts.iter().rposition(|s| s[main] <= units).unwrap_or(first);
        // the last key frame at or before the target may be some fragments back
        let (index, key) = loop {
            self.start_fragments(index);
            self.queue_fragment()?;
            let queue = &self.states[main].queue;
            if let Some(x) = queue.iter().rev().find(|x| x.key && x.pts <= units) {
                break (index, *x);
            }
            if index <= first {
                let start = Sample { dts: i64::MIN, pts: units.min(0), ..Sample::default() };
                break (index, queue.iter().find(|x| x.key).copied().unwrap_or(start));
            }
            index -= 1;
        };
        // other tracks may keep the same moment in an earlier fragment
        let shown = self.states[main].time(key.pts);
        let from = (0..self.states.len())
            .filter(|&i| i != main && self.states[i].enabled)
            .filter_map(|i| {
                let units = self.states[i].units(shown);
                self.starts[..index].iter().rposition(|s| s[i] <= units).filter(|_| {
                    self.starts.get(index).is_none_or(|s| s[i] > units)
                })
            })
            .fold(index, usize::min);
        if from != index {
            self.start_fragments(from);
            while self.next_fragment <= index && self.queue_fragment()? {}
        }
        let queue = &mut self.states[main].queue;
        while queue.front().is_some_and(|x| x.dts < key.dts) {
            queue.pop_front();
        }
        Ok(key.pts)
    }

    /// Empty the queues and continue from fragment `index`.
    fn start_fragments(&mut self, index: usize) {
        self.next_fragment = index;
        for (i, s) in self.states.iter_mut().enumerate() {
            s.queue.clear();
            s.fragment_end = self.starts.get(index).map_or(0, |x| x[i]);
        }
    }

    /// Drop the queued samples of a track that end before `units`.
    fn skip_queue(&mut self, track: usize, units: i64) -> Result<(), Error> {
        let queue = &mut self.states[track].queue;
        while queue.front().is_some_and(|x| x.pts.saturating_add(i64::from(x.duration)) <= units) {
            queue.pop_front();
        }
        Ok(())
    }
}

/// Units per second and length, from the body of "mvhd" or "mdhd".
fn scale_and_length(b: &[u8]) -> Option<(u32, u64)> {
    let (scale, length) = if *b.first()? == 1 {
        (be32(b, 20)?, be64(b, 24)?)
    } else {
        (be32(b, 12)?, u64::from(be32(b, 16)?))
    };
    // all ones means unknown
    let unknown = length == u64::MAX || length == u64::from(u32::MAX);
    Some((scale.max(1), if unknown { 0 } else { length }))
}

fn state(buf: &[u8], trak: Range<usize>, track: &Track, movie_scale: u32) -> Option<State> {
    let mdhd = find_path(buf, trak.clone(), &[b"mdia", b"mdhd"])?;
    let (scale, _) = scale_and_length(&buf[mdhd])?;
    let stbl = find_path(buf, trak.clone(), &[b"mdia", b"minf", b"stbl"])?;
    let frame_size = match (track.codec, track.kind) {
        (Codec::Pcm(f), Kind::Audio(a)) => u32::from(f.bits) / 8 * u32::from(a.channels),
        _ => 0,
    };
    let tables = Tables::new(buf, stbl, frame_size);
    let (shift, end) = edit(buf, trak, movie_scale, scale);
    Some(State {
        enabled: !track.encrypted,
        scale,
        shift,
        end,
        usual: tables.usual_duration(buf),
        fragment_end: tables.end(buf),
        tables,
        cursor: Cursor::default(),
        ahead: None,
        queue: VecDeque::new(),
    })
}

/// What the edit list asks for, in track units: the shift, which is the media time where the first real edit starts
/// less the length of the empty edits before it, and the media time where that edit ends.
fn edit(buf: &[u8], trak: Range<usize>, movie_scale: u32, scale: u32) -> (i64, i64) {
    let none = (0, i64::MAX);
    let Some(elst) = find_path(buf, trak, &[b"edts", b"elst"]) else { return none };
    let b = &buf[elst];
    let wide = b.first() == Some(&1);
    let count = be32(b, 4).unwrap_or(0);
    let mut delay = 0i64;
    for i in 0..count as usize {
        let (length, media) = if wide {
            match (be64(b, 8 + i * 20), be64(b, 16 + i * 20)) {
                (Some(l), Some(m)) => (l as i64, m as i64),
                _ => break,
            }
        } else {
            match (be32(b, 8 + i * 12), be32(b, 12 + i * 12)) {
                (Some(l), Some(m)) => (i64::from(l), i64::from(m as i32)),
                _ => break,
            }
        };
        if media >= 0 {
            // the length is counted in the coarser units of the movie: round it up, so that no sound is lost. More
            // edits after this one, or a length of 0, leave the end open
            let end = if length > 0 && count as usize == i + 1 {
                let units = (i128::from(length) + 1) * i128::from(scale) / i128::from(movie_scale);
                media.saturating_add(i64::try_from(units).unwrap_or(i64::MAX))
            } else {
                i64::MAX
            };
            return (media.saturating_sub(from_micros(to_micros(delay, movie_scale), scale)), end);
        }
        delay = delay.saturating_add(length.max(0));
    }
    none
}
