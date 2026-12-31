//! Writing a WebM file with one VP8 video track, as a screen recording makes it: packets come one at a time, their
//! times as they happened, and the file is readable up to the last whole cluster even if it is never finished.
//!
//! Times are milliseconds from the start of the recording. A cluster is kept in memory and written when the next
//! one begins: at a key frame, when it covers 30 s (a block's time is 16 bits), or when it holds 4 MB.
//! `finish` writes the last cluster and then puts the duration and the length of the file into the header.

use alloc::vec::Vec;

/// Where the file goes.
pub trait Sink {
    /// Write `data` at the end. False: it could not be written (a full disk).
    fn append(&mut self, data: &[u8]) -> bool;
    /// Write `data` over what is at `offset`.
    fn patch(&mut self, offset: u64, data: &[u8]) -> bool;
}

/// The sink refused.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Failed;

const CLUSTER_MS: u64 = 30_000;
const CLUSTER_BYTES: usize = 4 << 20;

/// An element with its id and a size of 4 bytes.
fn element(out: &mut Vec<u8>, id: u32, body: &[u8]) {
    let id = id.to_be_bytes();
    out.extend_from_slice(&id[id.iter().position(|b| *b != 0).unwrap_or(3)..]);
    out.extend_from_slice(&(body.len() as u32 | 0x1000_0000).to_be_bytes());
    out.extend_from_slice(body);
}

fn number(out: &mut Vec<u8>, id: u32, value: u64) {
    let bytes = value.to_be_bytes();
    element(out, id, &bytes[bytes.iter().position(|b| *b != 0).unwrap_or(7)..]);
}

/// The size of the segment as 8 bytes; all ones: not known.
fn long_size(value: u64) -> [u8; 8] {
    (value | 1 << 56).to_be_bytes()
}

pub struct Writer {
    /// Bytes written so far.
    length: u64,
    /// Where the segment's size and the duration's 8 bytes are.
    size_at: u64,
    duration_at: u64,
    cluster: Vec<u8>,
    cluster_time: u64,
}

impl Writer {
    /// Write the header of a recording of `width` x `height` pixels.
    pub fn new(sink: &mut impl Sink, width: u32, height: u32) -> Result<Writer, Failed> {
        let mut head = Vec::new();
        let mut ebml = Vec::new();
        number(&mut ebml, 0x4286, 1); // version, read version, longest id and size
        number(&mut ebml, 0x42F7, 1);
        number(&mut ebml, 0x42F2, 4);
        number(&mut ebml, 0x42F3, 8);
        element(&mut ebml, 0x4282, b"webm");
        number(&mut ebml, 0x4287, 4);
        number(&mut ebml, 0x4285, 2);
        element(&mut head, 0x1A45_DFA3, &ebml);

        head.extend_from_slice(&0x1853_8067u32.to_be_bytes()); // the segment
        let size_at = head.len() as u64;
        head.extend_from_slice(&[0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF]);

        let mut info = Vec::new();
        number(&mut info, 0x2A_D7B1, 1_000_000); // a time unit is a millisecond
        element(&mut info, 0x4D80, b"MeoOS");
        element(&mut info, 0x5741, b"MeoOS");
        element(&mut info, 0x4489, &0f64.to_be_bytes()); // the duration, last: patched at the end
        element(&mut head, 0x1549_A966, &info);
        let duration_at = head.len() as u64 - 8;

        let mut video = Vec::new();
        number(&mut video, 0xB0, width.into());
        number(&mut video, 0xBA, height.into());
        let mut track = Vec::new();
        number(&mut track, 0xD7, 1); // number, id, type video, no lacing
        number(&mut track, 0x73C5, 1);
        number(&mut track, 0x83, 1);
        number(&mut track, 0x9C, 0);
        element(&mut track, 0x86, b"V_VP8");
        element(&mut track, 0xE0, &video);
        let mut tracks = Vec::new();
        element(&mut tracks, 0xAE, &track);
        element(&mut head, 0x1654_AE6B, &tracks);

        if !sink.append(&head) {
            return Err(Failed);
        }
        Ok(Writer { length: head.len() as u64, size_at, duration_at, cluster: Vec::new(), cluster_time: 0 })
    }

    /// The length of the file as it is now, the cluster still in memory included.
    pub fn length(&self) -> u64 {
        self.length + self.cluster.len() as u64
    }

    /// Add the packet shown from `time` on. Times must not go back; the first packet is a key frame.
    pub fn frame(&mut self, sink: &mut impl Sink, data: &[u8], time: u64, key: bool) -> Result<(), Failed> {
        let late = time.saturating_sub(self.cluster_time);
        if self.cluster.is_empty() || key || late >= CLUSTER_MS || self.cluster.len() + data.len() > CLUSTER_BYTES {
            self.flush(sink)?;
            self.cluster_time = time;
            number(&mut self.cluster, 0xE7, time);
        }
        let mut block = Vec::new();
        block.try_reserve_exact(data.len() + 4).map_err(|_| Failed)?;
        block.push(0x81); // track 1
        block.extend_from_slice(&((time.saturating_sub(self.cluster_time)) as i16).to_be_bytes());
        block.push(if key { 0x80 } else { 0 });
        block.extend_from_slice(data);
        element(&mut self.cluster, 0xA3, &block);
        Ok(())
    }

    fn flush(&mut self, sink: &mut impl Sink) -> Result<(), Failed> {
        if self.cluster.is_empty() {
            return Ok(());
        }
        let mut whole = Vec::new();
        whole.try_reserve_exact(self.cluster.len() + 8).map_err(|_| Failed)?;
        element(&mut whole, 0x1F43_B675, &self.cluster);
        if !sink.append(&whole) {
            return Err(Failed);
        }
        self.length += whole.len() as u64;
        self.cluster.clear();
        Ok(())
    }

    /// End the recording, which lasted `duration` milliseconds.
    pub fn finish(mut self, sink: &mut impl Sink, duration: u64) -> Result<(), Failed> {
        self.flush(sink)?;
        let size = long_size(self.length - self.size_at - 8);
        if !sink.patch(self.size_at, &size) || !sink.patch(self.duration_at, &(duration as f64).to_be_bytes()) {
            return Err(Failed);
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{Codec, Kind, Packet, Reader};
    use alloc::vec;

    struct Memory(Vec<u8>, usize);

    impl Sink for Memory {
        fn append(&mut self, data: &[u8]) -> bool {
            self.0.extend_from_slice(data);
            self.0.len() <= self.1
        }
        fn patch(&mut self, offset: u64, data: &[u8]) -> bool {
            self.0[offset as usize..][..data.len()].copy_from_slice(data);
            true
        }
    }

    fn packets(file: &[u8]) -> Vec<(i64, bool, Vec<u8>)> {
        let mut reader = Reader::open(file).unwrap();
        let (mut all, mut p) = (Vec::new(), Packet::default());
        while reader.read(&mut p).unwrap() {
            all.push((p.time, p.key, p.data.clone()));
        }
        all
    }

    #[test]
    fn what_is_written_is_read_back() {
        let mut out = Memory(Vec::new(), usize::MAX);
        let mut w = Writer::new(&mut out, 801, 599).unwrap();
        // two key frames, and a long still stretch that needs a cluster of its own
        let given = [(0, true, vec![1; 3000]), (33, false, vec![2; 10]), (900, true, vec![3; 70_000]), (40_000, false, vec![4])];
        for (time, key, data) in &given {
            w.frame(&mut out, data, *time, *key).unwrap();
        }
        w.finish(&mut out, 41_000).unwrap();
        let reader = Reader::open(&out.0[..]).unwrap();
        assert_eq!(reader.duration(), Some(41_000_000));
        let track = &reader.tracks()[0];
        assert_eq!(track.codec, Codec::Vp8);
        assert!(matches!(track.kind, Kind::Video(v) if v.width == 801 && v.height == 599));
        let read: Vec<_> = given.iter().map(|(t, k, d)| (*t as i64 * 1000, *k, d.clone())).collect();
        assert_eq!(packets(&out.0), read);
    }

    #[test]
    fn an_unfinished_file_holds_the_whole_clusters() {
        let mut out = Memory(Vec::new(), usize::MAX);
        let mut w = Writer::new(&mut out, 64, 64).unwrap();
        w.frame(&mut out, &[1; 100], 0, true).unwrap();
        w.frame(&mut out, &[2; 100], 1000, true).unwrap();
        assert_eq!(packets(&out.0).len(), 1);
    }

    #[test]
    fn a_full_disk_is_reported() {
        let mut out = Memory(Vec::new(), 200);
        let mut w = Writer::new(&mut out, 64, 64).unwrap();
        w.frame(&mut out, &[1; 500], 0, true).unwrap();
        assert_eq!(w.finish(&mut out, 10), Err(Failed));
    }
}
