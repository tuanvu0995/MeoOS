//! WAV files with 16-bit PCM: the header a recorder writes and the parser a player uses. This is the only
//! sound file format of the system (docs/system/audio-design.md). No file access and no system calls here, only
//! bytes, so it is tested on the host (`tools/audio-test.sh`).
//!
//! Layout written (44 bytes, little-endian, then the samples):
//!
//! ```text
//!  0 "RIFF"   4 file length - 8   8 "WAVE"
//! 12 "fmt "  16 16               20 format 1 (PCM)   22 channels   24 rate   28 bytes/second
//! 32 bytes/frame                 34 bits (16)
//! 36 "data"  40 data length      44 samples: signed 16-bit, interleaved
//! ```
//!
//! A recording is made so that a crash leaves a playable file: the header is written first, samples are
//! appended, and the header is written again every [`SYNC_MS`] with the length so far. The reader also
//! accepts a file whose header length is 0 or larger than the file (the recorder never got to update it)
//! and then takes the length from the file.

/// Length of the header [`header`] writes; the samples of a recording start here.
pub const HEADER_LEN: usize = 44;
/// A recorder rewrites the header this often, in milliseconds.
pub const SYNC_MS: u64 = 5000;
/// Largest data length a WAV file can describe (the RIFF length is 32 bits and counts 36 bytes more).
pub const MAX_DATA: u32 = u32::MAX - 36;
/// How far [`parse`] looks for the `data` chunk: read at least this much of the file (or all of it).
pub const PARSE_LEN: usize = 4096;

/// Sample format. Samples are always signed 16-bit little-endian.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Spec {
    /// Frames per second, 8000..=48000.
    pub rate: u32,
    /// 1 or 2.
    pub channels: u16,
}

impl Spec {
    /// What the Voice Recorder writes: mono, 48 kHz.
    pub const RECORDING: Spec = Spec { rate: 48000, channels: 1 };

    /// Bytes of one frame (one sample per channel).
    pub fn frame_bytes(&self) -> u32 {
        self.channels as u32 * 2
    }

    fn valid(&self) -> bool {
        (self.channels == 1 || self.channels == 2) && (8000..=48000).contains(&self.rate)
    }
}

/// Why a file was refused.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Error {
    /// Not a RIFF/WAVE file.
    NotWav,
    /// The file ends inside the header, or has no `fmt ` or `data` chunk in the part that was read.
    Truncated,
    /// A WAV file, but not 16-bit PCM with 1 or 2 channels at 8000..=48000 Hz.
    Unsupported,
    /// The header contradicts itself (frame size or byte rate do not match the format).
    Corrupt,
}

/// What [`parse`] found.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Info {
    pub spec: Spec,
    /// Where the samples start in the file.
    pub data_offset: u64,
    /// Bytes of samples: whole frames only, and never past the end of the file.
    pub data_len: u64,
}

impl Info {
    /// Number of frames.
    pub fn frames(&self) -> u64 {
        self.data_len / self.spec.frame_bytes() as u64
    }

    /// Playing time in milliseconds.
    pub fn duration_ms(&self) -> u64 {
        self.frames() * 1000 / self.spec.rate as u64
    }

    /// File position of the frame that plays at `ms` (the end of the samples if `ms` is past the end): for seeking.
    pub fn offset_at_ms(&self, ms: u64) -> u64 {
        let frame = (ms.saturating_mul(self.spec.rate as u64) / 1000).min(self.frames());
        self.data_offset + frame * self.spec.frame_bytes() as u64
    }
}

/// The 44-byte header of a file with `data_len` bytes of samples.
pub fn header(spec: Spec, data_len: u32) -> [u8; HEADER_LEN] {
    let data_len = data_len.min(MAX_DATA);
    let frame = spec.frame_bytes();
    let mut h = [0u8; HEADER_LEN];
    h[0..4].copy_from_slice(b"RIFF");
    h[4..8].copy_from_slice(&(data_len + 36).to_le_bytes());
    h[8..12].copy_from_slice(b"WAVE");
    h[12..16].copy_from_slice(b"fmt ");
    h[16..20].copy_from_slice(&16u32.to_le_bytes());
    h[20..22].copy_from_slice(&1u16.to_le_bytes());
    h[22..24].copy_from_slice(&spec.channels.to_le_bytes());
    h[24..28].copy_from_slice(&spec.rate.to_le_bytes());
    h[28..32].copy_from_slice(&(spec.rate * frame).to_le_bytes());
    h[32..34].copy_from_slice(&(frame as u16).to_le_bytes());
    h[34..36].copy_from_slice(&16u16.to_le_bytes());
    h[36..40].copy_from_slice(b"data");
    h[40..44].copy_from_slice(&data_len.to_le_bytes());
    h
}

fn le16(b: &[u8], at: usize) -> u16 {
    u16::from_le_bytes([b[at], b[at + 1]])
}

fn le32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
}

/// Read the header. `head` is the start of the file (give [`PARSE_LEN`] bytes, or the whole file if it is
/// shorter) and `file_len` the length of the whole file. Chunks other than `fmt ` and `data` are skipped.
pub fn parse(head: &[u8], file_len: u64) -> Result<Info, Error> {
    if head.len() < 12 {
        return Err(if head.starts_with(b"RIFF") || head.is_empty() { Error::Truncated } else { Error::NotWav });
    }
    if &head[0..4] != b"RIFF" || &head[8..12] != b"WAVE" {
        return Err(Error::NotWav);
    }
    let mut spec: Option<Spec> = None;
    let mut at = 12usize;
    loop {
        if head.len() < at + 8 {
            return Err(Error::Truncated);
        }
        let id = &head[at..at + 4];
        let size = le32(head, at + 4) as u64;
        let body = at + 8;
        if id == b"fmt " {
            if size < 16 || head.len() < body + 16 {
                return Err(Error::Truncated);
            }
            let s = Spec { rate: le32(head, body + 4), channels: le16(head, body + 2) };
            if le16(head, body) != 1 || le16(head, body + 14) != 16 || !s.valid() {
                return Err(Error::Unsupported);
            }
            if le16(head, body + 12) as u32 != s.frame_bytes() || le32(head, body + 8) != s.rate * s.frame_bytes() {
                return Err(Error::Corrupt);
            }
            spec = Some(s);
        } else if id == b"data" {
            let spec = spec.ok_or(Error::Corrupt)?; // the format must come before the samples
            let offset = body as u64;
            let in_file = file_len.saturating_sub(offset);
            // 0 or more than the file holds: the writer did not finish; take what is there
            let len = if size == 0 || size > in_file { in_file } else { size };
            let frame = spec.frame_bytes() as u64;
            return Ok(Info { spec, data_offset: offset, data_len: len / frame * frame });
        }
        // chunks are padded to an even length
        let next = body as u64 + size + (size & 1);
        if next > head.len() as u64 {
            return Err(Error::Truncated);
        }
        at = next as usize;
    }
}

/// Book-keeping of a recording in progress: how many bytes of samples were appended and when the header
/// was last written. The caller does the file writes; this decides what goes in the header and when.
pub struct Recording {
    spec: Spec,
    data_len: u32,
    synced_len: u32,
    synced_ms: u64,
}

impl Recording {
    /// Start at time `now_ms` (any clock that counts milliseconds). Write [`Recording::header`] to the new
    /// file first.
    pub fn new(spec: Spec, now_ms: u64) -> Recording {
        Recording { spec, data_len: 0, synced_len: 0, synced_ms: now_ms }
    }

    /// The header for the samples appended so far: write it at offset 0.
    pub fn header(&self) -> [u8; HEADER_LEN] {
        header(self.spec, self.data_len)
    }

    /// How many of `bytes` more bytes of samples still fit (whole frames, up to the WAV limit). Append that
    /// many, then call [`Recording::appended`]. 0 means the file is full: stop the recording.
    pub fn room(&self, bytes: usize) -> usize {
        let frame = self.spec.frame_bytes() as usize;
        let left = (MAX_DATA - self.data_len) as usize;
        bytes.min(left) / frame * frame
    }

    /// `bytes` bytes of samples were appended to the file.
    pub fn appended(&mut self, bytes: usize) {
        self.data_len = self.data_len.saturating_add(bytes.min(MAX_DATA as usize) as u32).min(MAX_DATA);
    }

    /// Bytes of samples so far.
    pub fn data_len(&self) -> u32 {
        self.data_len
    }

    /// Length of the recording so far, in milliseconds.
    pub fn duration_ms(&self) -> u64 {
        (self.data_len / self.spec.frame_bytes()) as u64 * 1000 / self.spec.rate as u64
    }

    /// Is it time to write the header again? True [`SYNC_MS`] after the last time, if samples were added.
    pub fn sync_due(&self, now_ms: u64) -> bool {
        self.data_len != self.synced_len && now_ms.saturating_sub(self.synced_ms) >= SYNC_MS
    }

    /// The header was written at `now_ms`.
    pub fn synced(&mut self, now_ms: u64) {
        self.synced_len = self.data_len;
        self.synced_ms = now_ms;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;
    use alloc::vec::Vec;

    fn file(spec: Spec, header_len: u32, samples: usize) -> Vec<u8> {
        let mut f = header(spec, header_len).to_vec();
        f.extend((0..samples).flat_map(|i| (i as i16).to_le_bytes()));
        f
    }

    #[test]
    fn header_layout() {
        let h = header(Spec::RECORDING, 96000);
        assert_eq!(h.len(), 44);
        assert_eq!(&h[0..4], b"RIFF");
        assert_eq!(le32(&h, 4), 96000 + 36);
        assert_eq!(&h[8..16], b"WAVEfmt ");
        assert_eq!((le32(&h, 16), le16(&h, 20), le16(&h, 22)), (16, 1, 1));
        assert_eq!((le32(&h, 24), le32(&h, 28), le16(&h, 32), le16(&h, 34)), (48000, 96000, 2, 16));
        assert_eq!(&h[36..40], b"data");
        assert_eq!(le32(&h, 40), 96000);
        let s = header(Spec { rate: 44100, channels: 2 }, 8);
        assert_eq!((le16(&s, 22), le32(&s, 28), le16(&s, 32)), (2, 176400, 4));
        // a length that does not fit is limited, never wrapped around
        assert_eq!(le32(&header(Spec::RECORDING, u32::MAX), 4), u32::MAX);
    }

    #[test]
    fn read_back() {
        let f = file(Spec::RECORDING, 2000, 1000);
        let i = parse(&f, f.len() as u64).unwrap();
        assert_eq!(i, Info { spec: Spec::RECORDING, data_offset: 44, data_len: 2000 });
        assert_eq!((i.frames(), i.duration_ms()), (1000, 20));
        assert_eq!(&f[i.data_offset as usize + 2..i.data_offset as usize + 4], &1i16.to_le_bytes());
        // only the start of a long file needs to be read
        assert_eq!(parse(&f[..44], f.len() as u64), Ok(i));

        let st = Spec { rate: 44100, channels: 2 };
        let f = file(st, 4 * 44100, 2 * 44100);
        let i = parse(&f, f.len() as u64).unwrap();
        assert_eq!((i.spec, i.frames(), i.duration_ms()), (st, 44100, 1000));
        assert_eq!(i.offset_at_ms(0), 44);
        assert_eq!(i.offset_at_ms(500), 44 + 22050 * 4);
        assert_eq!(i.offset_at_ms(1), 44 + 44 * 4); // whole frames
        assert_eq!(i.offset_at_ms(u64::MAX), 44 + 44100 * 4); // past the end: the end
    }

    #[test]
    fn unfinished_recording_is_playable() {
        // the header was never updated (length 0): everything in the file counts
        let f = file(Spec::RECORDING, 0, 500);
        assert_eq!(parse(&f, f.len() as u64).unwrap().data_len, 1000);
        // the header was updated 5 s ago, more samples followed: the header's length is kept
        let f = file(Spec::RECORDING, 600, 500);
        assert_eq!(parse(&f, f.len() as u64).unwrap().data_len, 600);
        // the header promises more than the file has (the disk filled up, or the file was cut)
        let f = file(Spec::RECORDING, 5000, 500);
        assert_eq!(parse(&f, f.len() as u64).unwrap().data_len, 1000);
        // half a frame at the end is dropped
        let st = Spec { rate: 8000, channels: 2 };
        let mut f = file(st, 0, 4);
        f.extend([1, 2, 3]);
        assert_eq!(parse(&f, f.len() as u64).unwrap().data_len, 8);
        // a header and nothing else is an empty recording
        let f = file(Spec::RECORDING, 0, 0);
        let i = parse(&f, f.len() as u64).unwrap();
        assert_eq!((i.data_len, i.duration_ms(), i.offset_at_ms(100)), (0, 0, 44));
    }

    #[test]
    fn other_chunks_are_skipped() {
        // "LIST" with an odd length (padded to even) between the format and the samples, as other programs write
        let mut f = header(Spec::RECORDING, 0)[..36].to_vec();
        f.extend(b"LIST");
        f.extend(5u32.to_le_bytes());
        f.extend(b"INFO\0\0"); // 5 bytes and the padding byte
        f.extend(b"data");
        f.extend(4u32.to_le_bytes());
        f.extend([1, 0, 2, 0]);
        let i = parse(&f, f.len() as u64).unwrap();
        assert_eq!((i.data_offset, i.data_len), (58, 4));
        // a format chunk longer than 16 bytes (an extension) is accepted
        let mut g = header(Spec::RECORDING, 0)[..36].to_vec();
        g[16..20].copy_from_slice(&18u32.to_le_bytes());
        g.extend([0, 0]);
        g.extend(b"data");
        g.extend(2u32.to_le_bytes());
        g.extend([7, 0]);
        assert_eq!(parse(&g, g.len() as u64).unwrap().data_offset, 46);
        // the data chunk lies beyond what was read
        let mut far = header(Spec::RECORDING, 0)[..36].to_vec();
        far.extend(b"junk");
        far.extend(100000u32.to_le_bytes());
        assert_eq!(parse(&far, 200000), Err(Error::Truncated));
    }

    #[test]
    fn malformed_files_are_refused() {
        let good = file(Spec::RECORDING, 4, 2);
        let n = good.len() as u64;
        assert_eq!(parse(&[], 0), Err(Error::Truncated));
        assert_eq!(parse(b"hello, this is text", 19), Err(Error::NotWav));
        assert_eq!(parse(b"RIFF", 4), Err(Error::Truncated));
        assert_eq!(parse(b"OggS", 4), Err(Error::NotWav));
        for cut in 12..44 {
            assert_eq!(parse(&good[..cut], cut as u64), Err(Error::Truncated), "cut at {}", cut);
        }
        let change = |at: usize, bytes: &[u8]| {
            let mut f = good.clone();
            f[at..at + bytes.len()].copy_from_slice(bytes);
            parse(&f, n)
        };
        assert_eq!(change(0, b"RIFX"), Err(Error::NotWav));
        assert_eq!(change(8, b"AVI "), Err(Error::NotWav));
        assert_eq!(change(20, &3u16.to_le_bytes()), Err(Error::Unsupported)); // floating point
        assert_eq!(change(20, &0xFFFEu16.to_le_bytes()), Err(Error::Unsupported)); // extensible
        assert_eq!(change(22, &0u16.to_le_bytes()), Err(Error::Unsupported)); // no channels
        assert_eq!(change(22, &6u16.to_le_bytes()), Err(Error::Unsupported));
        assert_eq!(change(24, &0u32.to_le_bytes()), Err(Error::Unsupported)); // rate 0: no division by it later
        assert_eq!(change(24, &96000u32.to_le_bytes()), Err(Error::Unsupported));
        assert_eq!(change(34, &8u16.to_le_bytes()), Err(Error::Unsupported));
        assert_eq!(change(34, &24u16.to_le_bytes()), Err(Error::Unsupported));
        assert_eq!(change(32, &4u16.to_le_bytes()), Err(Error::Corrupt)); // frame size does not match
        assert_eq!(change(28, &1u32.to_le_bytes()), Err(Error::Corrupt)); // byte rate does not match
        assert_eq!(change(16, &8u32.to_le_bytes()), Err(Error::Truncated)); // format chunk too short
        assert_eq!(change(12, b"data"), Err(Error::Corrupt)); // samples before any format
        assert_eq!(change(36, b"junk"), Err(Error::Truncated)); // no data chunk at all
        // chunk sizes near the 32-bit limit must not overflow or loop
        let mut huge = good.clone();
        huge[36..40].copy_from_slice(b"junk");
        huge[40..44].copy_from_slice(&u32::MAX.to_le_bytes());
        assert_eq!(parse(&huge, n), Err(Error::Truncated));
        assert_eq!(parse(&good, n).map(|i| i.data_len), Ok(4));
        // every single-byte change of a good header either parses or is refused: nothing panics
        for at in 0..44 {
            for v in [0u8, 1, 0x7F, 0x80, 0xFF] {
                let mut f = good.clone();
                f[at] = v;
                let _ = parse(&f, n).map(|i| (i.frames(), i.duration_ms(), i.offset_at_ms(5)));
            }
        }
    }

    #[test]
    fn recording_updates_its_header() {
        let mut r = Recording::new(Spec::RECORDING, 1000);
        let mut f = r.header().to_vec();
        assert_eq!(parse(&f, 44).unwrap().data_len, 0);
        assert!(!r.sync_due(1000 + SYNC_MS)); // nothing recorded yet: nothing to write
        let chunk = vec![0u8; 960]; // 10 ms
        let mut now = 1000;
        let mut syncs = 0;
        for _ in 0..1200 {
            // 12 s
            let n = r.room(chunk.len());
            assert_eq!(n, 960);
            f.extend(&chunk[..n]);
            r.appended(n);
            now += 10;
            if r.sync_due(now) {
                f[..44].copy_from_slice(&r.header());
                r.synced(now);
                syncs += 1;
                assert_eq!(parse(&f, f.len() as u64).unwrap().data_len, r.data_len() as u64);
            }
        }
        assert_eq!(syncs, 2); // at 5 s and at 10 s
        assert_eq!((r.data_len(), r.duration_ms()), (1_152_000, 12000));
        // a crash now: the header on disk is from the 10 s mark, and the file plays up to there
        let i = parse(&f, f.len() as u64).unwrap();
        assert_eq!(i.duration_ms(), 10000);
        // a clean stop writes the header once more
        f[..44].copy_from_slice(&r.header());
        assert_eq!(parse(&f, f.len() as u64).unwrap().duration_ms(), 12000);
    }

    #[test]
    fn recording_stops_at_the_format_limit() {
        let mut r = Recording::new(Spec { rate: 48000, channels: 2 }, 0);
        assert_eq!(r.room(7), 4); // whole frames only
        r.appended(MAX_DATA as usize - 6);
        assert_eq!(r.room(100), 4); // 6 bytes are left: one frame
        r.appended(4);
        assert_eq!(r.room(100), 0);
        r.appended(usize::MAX);
        assert_eq!(r.data_len(), MAX_DATA);
        assert_eq!(le32(&r.header(), 4), u32::MAX);
    }
}
