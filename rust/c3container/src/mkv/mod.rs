//! Matroska and WebM (.mkv, .webm). The file is one Segment holding descriptions, then Clusters of about a
//! second of blocks each, and usually an index (Cues). Files still open at both ends are read too: a Segment or
//! Cluster of unknown size, no index, no duration, and a last Cluster that was cut off (MeoOS screen
//! recordings after a power cut look like that).
//!
//! Because blocks sit directly inside clusters, `read` walks one flat list of elements and steps into clusters
//! and out of them without keeping a stack.

mod block;
mod ebml;
mod entry;

use crate::media::{Codec, Packet, Track};
use crate::source::{Error, Source, Window};
use crate::{primary, MAX_PACKET, MAX_TRACKS};
use alloc::collections::VecDeque;
use alloc::vec::Vec;
use block::{block, frames, Block};
use ebml::{element, float, id, int, uint, Element, Elements};
use entry::Entry;

/// Largest description element (tracks, index, information) read into memory.
const MAX_HEADER: u64 = 16 << 20;
/// Most clusters remembered for seeking; at one per second this is twelve days.
const MAX_CLUSTERS: usize = 1 << 20;
/// Most elements before the first cluster.
const MAX_TOP: usize = 4096;

pub(crate) fn probe(head: &[u8; 8]) -> bool {
    head[..4] == id::EBML.to_be_bytes()
}

/// A frame found in a block and not read yet.
struct Frame {
    track: usize,
    offset: u64,
    size: u64,
    time: i64,
    duration: i64,
    key: bool,
    trim_end: i64,
}

/// Where a key frame is, so that reading can continue there.
#[derive(Clone, Copy)]
struct Place {
    at: u64,
    cluster_time: i64,
    cluster_end: Option<u64>,
    /// Microseconds.
    time: i64,
}

pub(crate) struct Mkv<S> {
    w: Window<S>,
    tracks: Vec<Track>,
    entries: Vec<Entry>,
    enabled: Vec<bool>,
    /// Nanoseconds per timestamp unit.
    scale: i64,
    duration: Option<i64>,
    segment: u64,
    segment_end: u64,
    /// Position of the index, when the file states it.
    cues: Option<u64>,
    /// The index: (time in timestamp units, position of the cluster), sorted. `None` until the first seek.
    index: Option<Vec<(i64, u64)>>,
    /// Clusters found by stepping over them: (position, time in timestamp units).
    clusters: Vec<(u64, i64)>,
    /// Where stepping continues; `None` when the end was reached.
    unseen: Option<u64>,
    first_cluster: u64,

    at: u64,
    cluster_time: i64,
    cluster_end: Option<u64>,
    queue: VecDeque<Frame>,
    laced: Vec<(u64, u64)>,
}

/// Whether an element can only stand directly in the Segment, so that it ends a cluster of unknown size.
fn top_level(what: u32) -> bool {
    matches!(
        what,
        id::CLUSTER | id::CUES | id::TAGS | id::SEEK_HEAD | id::INFO | id::TRACKS | id::CHAPTERS | id::ATTACHMENTS
    )
}

impl<S: Source> Mkv<S> {
    pub fn open(mut w: Window<S>) -> Result<Self, Error> {
        let len = w.len();
        let ebml = element(&mut w, 0, len)?;
        let mut buf = Vec::new();
        let ebml_end = ebml.end.ok_or(Error::Malformed)?;
        w.read_vec(ebml.body, ebml_end - ebml.body, MAX_HEADER, &mut buf)?;
        let kind = Elements(&buf).find(|e| e.0 == id::DOC_TYPE).map(|e| ebml::text(e.1));
        if !matches!(kind.as_deref(), Some("webm" | "matroska")) {
            return Err(Error::Unsupported);
        }
        let mut at = ebml_end;
        let segment = loop {
            let e = element(&mut w, at, len)?;
            match e.id {
                id::SEGMENT => break e,
                id::VOID | id::CRC => at = e.end.ok_or(Error::Malformed)?,
                _ => return Err(Error::Malformed),
            }
        };
        let mut file = Mkv {
            w,
            tracks: Vec::new(),
            entries: Vec::new(),
            enabled: Vec::new(),
            scale: 1_000_000,
            duration: None,
            segment: segment.body,
            segment_end: segment.end.unwrap_or(len).min(len),
            cues: None,
            index: None,
            clusters: Vec::new(),
            unseen: None,
            first_cluster: len,
            at: segment.body,
            cluster_time: 0,
            cluster_end: None,
            queue: VecDeque::new(),
            laced: Vec::new(),
        };
        file.read_descriptions(&mut buf)?;
        Ok(file)
    }

    /// Everything before the first cluster, and the track list from elsewhere if it is not there.
    fn read_descriptions(&mut self, buf: &mut Vec<u8>) -> Result<(), Error> {
        let (mut info, mut tracks) = (None, None);
        let mut duration = 0.0;
        let mut at = self.segment;
        for _ in 0..MAX_TOP {
            let e = match element(&mut self.w, at, self.segment_end) {
                Err(Error::Truncated) => break,
                r => r?,
            };
            if e.id == id::CLUSTER {
                self.first_cluster = at;
                break;
            }
            match e.id {
                id::SEEK_HEAD => {
                    self.load(&e, buf)?;
                    for (_, b) in Elements(buf).filter(|x| x.0 == id::SEEK) {
                        let get = |what| Elements(b).find(|x| x.0 == what).map(|x| uint(x.1));
                        let (Some(what), Some(pos)) = (get(id::SEEK_ID), get(id::SEEK_POSITION)) else { continue };
                        let pos = self.segment.saturating_add(pos);
                        match what as u32 {
                            id::INFO => info = Some(pos),
                            id::TRACKS => tracks = Some(pos),
                            id::CUES => self.cues = Some(pos),
                            _ => {}
                        }
                    }
                }
                id::INFO => {
                    self.load(&e, buf)?;
                    duration = self.read_info(buf);
                    info = None;
                }
                id::TRACKS => {
                    self.load(&e, buf)?;
                    self.read_tracks(buf);
                }
                id::CUES => self.cues = Some(at),
                _ => {}
            }
            at = e.end.ok_or(Error::Malformed)?;
        }
        for (pos, what) in [(info, id::INFO), (tracks, id::TRACKS)] {
            let Some(pos) = pos.filter(|_| what == id::INFO || self.tracks.is_empty()) else { continue };
            let Ok(e) = element(&mut self.w, pos, self.segment_end) else { continue };
            // an information element already read clears `info`, but the seek head may come after it
            if e.id != what || what == id::INFO && duration != 0.0 {
                continue;
            }
            self.load(&e, buf)?;
            if what == id::INFO {
                duration = self.read_info(buf);
            } else {
                self.read_tracks(buf);
            }
        }
        if self.tracks.is_empty() {
            return Err(Error::Malformed);
        }
        let micros = duration * self.scale as f64 / 1000.0;
        self.duration = (micros >= 1.0).then_some(micros as i64);
        self.at = self.first_cluster;
        self.unseen = Some(self.first_cluster);
        Ok(())
    }

    fn load(&mut self, e: &Element, buf: &mut Vec<u8>) -> Result<(), Error> {
        let end = e.end.ok_or(Error::Malformed)?;
        self.w.read_vec(e.body, end - e.body, MAX_HEADER, buf)
    }

    /// Sets the timestamp scale and returns the duration in timestamp units, 0 when absent.
    fn read_info(&mut self, b: &[u8]) -> f64 {
        let mut duration = 0.0;
        for (what, b) in Elements(b) {
            match what {
                id::TIMESTAMP_SCALE => self.scale = i64::try_from(uint(b)).unwrap_or(0).max(1),
                id::DURATION => duration = float(b),
                _ => {}
            }
        }
        duration
    }

    fn read_tracks(&mut self, b: &[u8]) {
        for (_, b) in Elements(b).filter(|e| e.0 == id::TRACK_ENTRY) {
            if self.tracks.len() == MAX_TRACKS {
                break;
            }
            if let Some(e) = entry::entry(b) {
                self.enabled.push(!e.track.encrypted);
                self.tracks.push(e.track.clone());
                self.entries.push(e);
            }
        }
    }

    pub fn tracks(&self) -> &[Track] {
        &self.tracks
    }

    pub fn duration(&self) -> Option<i64> {
        self.duration
    }

    pub fn enable(&mut self, track: usize, on: bool) {
        if let Some(e) = self.enabled.get_mut(track) {
            *e = on && !self.tracks[track].encrypted;
            self.index = None; // it belongs to one track, and that may be another one now
        }
    }

    /// Timestamp units to microseconds, for a track.
    fn micros(&self, track: usize, units: i64) -> i64 {
        let ns = i128::from(units) * i128::from(self.scale) - i128::from(self.entries[track].delay);
        ns.div_euclid(1000).clamp(i128::from(i64::MIN), i128::from(i64::MAX)) as i64
    }

    fn track_index(&self, number: u64) -> Option<usize> {
        self.tracks.iter().position(|t| t.id == number)
    }

    pub fn read(&mut self, packet: &mut Packet) -> Result<bool, Error> {
        loop {
            if let Some(f) = self.queue.pop_front() {
                let prefix = &self.entries[f.track].prefix;
                match self.w.read_vec(f.offset, f.size, MAX_PACKET, &mut packet.data) {
                    Err(Error::Truncated) => return Ok(false),
                    r => r?,
                }
                if !prefix.is_empty() {
                    packet.data.splice(0..0, prefix.iter().copied());
                }
                if self.entries[f.track].skip_lines != 0 {
                    let mut left = self.entries[f.track].skip_lines;
                    packet.data.retain(|&c| {
                        let keep = left == 0;
                        left -= usize::from(c == b'\n' && left != 0);
                        keep
                    });
                }
                packet.track = f.track;
                packet.time = f.time;
                packet.duration = f.duration;
                packet.key = f.key;
                packet.trim_end = f.trim_end;
                return Ok(true);
            }
            if self.at >= self.segment_end {
                return Ok(false);
            }
            match self.step() {
                Ok(()) => {}
                Err(Error::Truncated) => return Ok(false),
                Err(Error::Malformed) => {
                    // lose the rest of a damaged cluster rather than the rest of the film
                    match self.cluster_end.take() {
                        Some(end) if end > self.at => self.at = end,
                        _ => return Err(Error::Malformed),
                    }
                }
                Err(e) => return Err(e),
            }
        }
    }

    /// Handle the element at the reading position and move past it, or into it for a cluster.
    fn step(&mut self) -> Result<(), Error> {
        let e = element(&mut self.w, self.at, self.segment_end)?;
        if e.id == id::CLUSTER {
            self.at = e.body;
            self.cluster_time = 0;
            self.cluster_end = e.end;
            return Ok(());
        }
        let end = e.end.ok_or(Error::Malformed)?;
        if !top_level(e.id) && self.cluster_end.is_some_and(|c| end > c) {
            return Err(Error::Malformed);
        }
        match e.id {
            id::TIMESTAMP => self.cluster_time = self.number(&e)?,
            id::SIMPLE_BLOCK => {
                let b = block(&mut self.w, e.body, end)?;
                self.queue_block(&b, b.key, None, 0)?;
            }
            id::BLOCK_GROUP => {
                let g = self.group(&e)?;
                if let Some(b) = g.block {
                    self.queue_block(&b, g.key, g.duration, g.trim_end)?;
                }
            }
            _ => {}
        }
        self.at = end;
        Ok(())
    }

    /// The value of a small integer element.
    fn number(&mut self, e: &Element) -> Result<i64, Error> {
        Ok(i64::try_from(uint(self.small(e, &mut [0; 8])?)).unwrap_or(i64::MAX))
    }

    fn small<'a>(&mut self, e: &Element, b: &'a mut [u8; 8]) -> Result<&'a [u8], Error> {
        let n = e.end.map_or(9, |end| end - e.body) as usize;
        let b = b.get_mut(..n).ok_or(Error::Malformed)?;
        self.w.read(e.body, b)?;
        Ok(b)
    }

    fn group(&mut self, group: &Element) -> Result<Group, Error> {
        let mut g = Group { block: None, key: true, duration: None, trim_end: 0 };
        let end = group.end.ok_or(Error::Malformed)?;
        let mut at = group.body;
        while at < end {
            let e = element(&mut self.w, at, end)?;
            let e_end = e.end.filter(|&x| x <= end).ok_or(Error::Malformed)?;
            match e.id {
                id::BLOCK => g.block = Some(block(&mut self.w, e.body, e_end)?),
                id::BLOCK_DURATION => g.duration = Some(self.number(&e)?),
                id::REFERENCE_BLOCK => g.key = false,
                id::DISCARD_PADDING => g.trim_end = int(self.small(&e, &mut [0; 8])?).max(0) / 1000,
                _ => {}
            }
            at = e_end;
        }
        Ok(g)
    }

    fn queue_block(&mut self, b: &Block, key: bool, duration: Option<i64>, trim_end: i64) -> Result<(), Error> {
        let Some(track) = self.track_index(b.track).filter(|&t| self.enabled[t]) else { return Ok(()) };
        let mut laced = core::mem::take(&mut self.laced);
        let found = frames(&mut self.w, b, &mut laced);
        if found.is_ok() {
            let time = self.micros(track, self.cluster_time.saturating_add(i64::from(b.time)));
            let one = self.entries[track].frame_duration;
            let count = laced.len() as i64;
            let whole = duration.map(|d| (i128::from(d) * i128::from(self.scale) / 1000).min(1 << 62) as i64);
            for (i, &(offset, size)) in laced.iter().enumerate() {
                let i = i as i64;
                self.queue.push_back(Frame {
                    track,
                    offset,
                    size,
                    // frames after the first have no time of their own, only the usual length to count with
                    time: time.saturating_add(one.saturating_mul(i) / 1000),
                    duration: whole.map_or(one / 1000, |d| d / count),
                    key,
                    trim_end: if i == count - 1 { trim_end } else { 0 },
                });
            }
        }
        self.laced = laced;
        found
    }

    // Seeking ------------------------------------------------------------------------------------------------

    /// The index of the file for `track`, or an empty list.
    fn read_cues(&mut self, track: usize) -> Vec<(i64, u64)> {
        let mut out = Vec::new();
        let mut buf = Vec::new();
        let Some(pos) = self.cues else { return out };
        let Ok(e) = element(&mut self.w, pos, self.segment_end) else { return out };
        if e.id != id::CUES || self.load(&e, &mut buf).is_err() {
            return out;
        }
        let number = self.tracks[track].id;
        for (_, point) in Elements(&buf).filter(|e| e.0 == id::CUE_POINT) {
            let time = Elements(point).find(|e| e.0 == id::CUE_TIME).map(|e| uint(e.1));
            for (_, p) in Elements(point).filter(|e| e.0 == id::CUE_TRACK_POSITIONS) {
                let get = |what| Elements(p).find(|e| e.0 == what).map(|e| uint(e.1));
                if let (Some(t), Some(n), Some(at)) = (time, get(id::CUE_TRACK), get(id::CUE_CLUSTER_POSITION)) {
                    if n == number {
                        out.push((i64::try_from(t).unwrap_or(i64::MAX), self.segment.saturating_add(at)));
                    }
                }
            }
        }
        out.sort_unstable();
        out
    }

    /// Step over clusters, noting each one, until one starts after `units` or the file ends.
    fn find_clusters(&mut self, units: i64) -> Result<(), Error> {
        while let Some(at) = self.unseen {
            if self.clusters.last().is_some_and(|c| c.1 > units) || self.clusters.len() >= MAX_CLUSTERS {
                break;
            }
            self.unseen = match self.step_over(at) {
                Ok(next) => next,
                Err(Error::Truncated | Error::Malformed) => None,
                Err(e) => return Err(e),
            };
        }
        Ok(())
    }

    /// Note the element at `at` if it is a cluster, and return the position of the next one.
    fn step_over(&mut self, at: u64) -> Result<Option<u64>, Error> {
        if at >= self.segment_end {
            return Ok(None);
        }
        let e = element(&mut self.w, at, self.segment_end)?;
        if e.id != id::CLUSTER {
            return Ok(e.end);
        }
        let limit = e.end.unwrap_or(self.segment_end).min(self.segment_end);
        let mut inner = e.body;
        let mut noted = false;
        while inner < limit {
            let x = element(&mut self.w, inner, limit)?;
            if e.end.is_none() && top_level(x.id) {
                return Ok(Some(inner));
            }
            if x.id == id::TIMESTAMP && !noted {
                let time = self.number(&x)?;
                self.clusters.push((at, time));
                noted = true;
            }
            if noted && e.end.is_some() {
                break;
            }
            inner = x.end.ok_or(Error::Malformed)?;
        }
        Ok(e.end)
    }

    /// Look through the blocks of `track` in the cluster at `at` and return its last key frame shown at or before
    /// `time`; with `first`, its first key frame. The other result is the end of the last frame seen.
    fn scan(&mut self, at: u64, track: usize, time: i64, first: bool) -> Result<(Option<Place>, i64), Error> {
        let cluster = element(&mut self.w, at, self.segment_end)?;
        let (mut found, mut last) = (None, 0);
        if cluster.id != id::CLUSTER {
            return Err(Error::Malformed);
        }
        let limit = cluster.end.unwrap_or(self.segment_end).min(self.segment_end);
        let mut pos = cluster.body;
        let mut cluster_time = 0;
        while pos < limit {
            let e = match element(&mut self.w, pos, limit) {
                Err(Error::Truncated | Error::Malformed) => break,
                r => r?,
            };
            if top_level(e.id) {
                break;
            }
            let Some(end) = e.end.filter(|&x| x <= limit) else { break };
            let seen = match e.id {
                id::TIMESTAMP => {
                    cluster_time = self.number(&e)?;
                    None
                }
                id::SIMPLE_BLOCK => block(&mut self.w, e.body, end).ok().map(|b| (b, b.key, None)),
                id::BLOCK_GROUP => self.group(&e).ok().and_then(|g| Some((g.block?, g.key, g.duration))),
                _ => None,
            };
            if let Some((b, key, duration)) = seen.filter(|s| s.0.track == self.tracks[track].id) {
                let units = cluster_time.saturating_add(i64::from(b.time));
                let shown = self.micros(track, units);
                let end = match duration {
                    Some(d) => self.micros(track, units.saturating_add(d)),
                    None => shown.saturating_add(self.entries[track].frame_duration / 1000),
                };
                last = last.max(end);
                if key && (first || shown <= time) {
                    found = Some(Place { at: pos, cluster_time, cluster_end: cluster.end, time: shown });
                    if first {
                        break;
                    }
                }
            }
            pos = end;
        }
        Ok((found, last))
    }

    pub fn seek(&mut self, time: i64) -> Result<i64, Error> {
        let Some(track) = primary(&self.tracks, |i| self.enabled[i]) else { return Ok(time.max(0)) };
        if self.index.is_none() {
            self.index = Some(self.read_cues(track));
        }
        let ns = i128::from(time) * 1000 + 999 + i128::from(self.entries[track].delay);
        let units = i64::try_from(ns.div_euclid(i128::from(self.scale))).unwrap_or(i64::MAX);
        let place = match self.seek_cues(track, time, units)? {
            Some(p) => Some(p),
            None => self.seek_clusters(track, time, units)?,
        };
        self.queue.clear();
        match place {
            Some(p) => {
                (self.at, self.cluster_time, self.cluster_end) = (p.at, p.cluster_time, p.cluster_end);
                Ok(p.time)
            }
            None => {
                (self.at, self.cluster_time, self.cluster_end) = (self.first_cluster, 0, None);
                Ok(0)
            }
        }
    }

    /// Seek with the file's index. `None` when it has nothing useful: it is only ever a hint.
    fn seek_cues(&mut self, track: usize, time: i64, units: i64) -> Result<Option<Place>, Error> {
        let index = self.index.as_deref().unwrap_or_default();
        let Some(i) = index.partition_point(|c| c.0 <= units).checked_sub(1) else { return Ok(None) };
        match self.scan(index[i].1, track, time, false) {
            Ok((place, _)) => Ok(place),
            Err(Error::Io(e)) => Err(Error::Io(e)),
            Err(_) => Ok(None),
        }
    }

    /// Seek by stepping over the clusters from the start of the file, then looking back for a key frame.
    fn seek_clusters(&mut self, track: usize, time: i64, units: i64) -> Result<Option<Place>, Error> {
        self.find_clusters(units)?;
        // a block can lie up to 32768 units before its cluster's time, but writers count upwards from it
        let after = self.clusters.partition_point(|c| c.1 <= units);
        for i in (0..after).rev() {
            if let (Some(p), _) = self.scan(self.clusters[i].0, track, time, false)? {
                return Ok(Some(p));
            }
        }
        for i in 0..self.clusters.len() {
            if let (Some(p), _) = self.scan(self.clusters[i].0, track, time, true)? {
                return Ok(Some(p));
            }
        }
        Ok(None)
    }

    pub fn measure_duration(&mut self) -> Result<i64, Error> {
        if let Some(d) = self.duration {
            return Ok(d);
        }
        self.find_clusters(i64::MAX)?;
        let mut end = 0;
        for &(at, _) in self.clusters.clone().iter().rev() {
            for t in 0..self.tracks.len() {
                if self.tracks[t].codec != Codec::Unknown {
                    end = end.max(self.scan(at, t, 0, false)?.1);
                }
            }
            if end != 0 {
                break;
            }
        }
        self.duration = Some(end);
        Ok(end)
    }
}

struct Group {
    block: Option<Block>,
    key: bool,
    duration: Option<i64>,
    /// Microseconds.
    trim_end: i64,
}
