//! c3container: readers for media container files (and a WebM writer for screen recordings), shared by the Video, Music and Capture apps. `no_std` with
//! `alloc`, no dependencies, no `unsafe`, no kernel calls: the file comes in through the `Source` trait, so the
//! whole crate is tested on the host (`cargo test`, and `tools/container-test.py` against FFmpeg).
//!
//! Layout: `source` reads the file through a small window, `media` holds the types both formats share, `mp4`
//! reads MP4 and QuickTime files, `mkv` reads Matroska and WebM files, `subtitle` reads .srt and .vtt files and
//! the text of subtitle packets, `webm` writes a recording. Nothing here decodes sound or pictures.
//!
//! Every file is treated as hostile: sizes are checked against the file length before memory is reserved, the
//! limits are named constants, and a damaged file ends in an `Error` or an early end, never in a panic.
//! See docs/apps/media-containers.md.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

extern crate alloc;

pub mod media;
pub mod mkv;
pub mod mp4;
pub mod source;
pub mod subtitle;
pub mod webm;

pub use media::{AudioInfo, Codec, Kind, Packet, PcmFormat, Track, VideoInfo};
pub use source::{Error, Source};

use alloc::vec::Vec;
use source::Window;

/// Largest packet the readers accept, in bytes. A 4K key frame is a few megabytes.
pub const MAX_PACKET: u64 = 32 << 20;
/// Largest number of tracks the readers keep; the rest are ignored.
pub const MAX_TRACKS: usize = 64;

enum Format<S> {
    Mp4(mp4::Mp4<S>),
    Mkv(mkv::Mkv<S>),
}

/// An open media file: a list of tracks, and packets in decoding order. All times are in microseconds.
pub struct Reader<S> {
    format: Format<S>,
}

impl<S: Source> Reader<S> {
    /// Open a file. The format is recognised by its content, not its name. Every track that is not encrypted
    /// starts enabled.
    pub fn open(source: S) -> Result<Self, Error> {
        let mut w = Window::new(source);
        let mut head = [0u8; 8];
        w.read(0, &mut head).map_err(|e| if e == Error::Truncated { Error::Unsupported } else { e })?;
        let format = if mkv::probe(&head) {
            Format::Mkv(mkv::Mkv::open(w)?)
        } else if mp4::probe(&head) {
            Format::Mp4(mp4::Mp4::open(w)?)
        } else {
            return Err(Error::Unsupported);
        };
        Ok(Reader { format })
    }

    /// The tracks in file order. `Packet::track` is an index into this list.
    pub fn tracks(&self) -> &[Track] {
        match &self.format {
            Format::Mp4(f) => f.tracks(),
            Format::Mkv(f) => f.tracks(),
        }
    }

    /// The tags of an MP4 file ("ilst"), such as title and cover, as the file stores them; empty for other files.
    pub fn mp4_tags(&self) -> Vec<mp4::Tag<'_>> {
        match &self.format {
            Format::Mp4(f) => f.tags(),
            Format::Mkv(_) => Vec::new(),
        }
    }

    /// Choose whether `read` returns packets of a track. Call `seek` afterwards when a track is enabled in the
    /// middle of a file.
    pub fn enable(&mut self, track: usize, on: bool) {
        match &mut self.format {
            Format::Mp4(f) => f.enable(track, on),
            Format::Mkv(f) => f.enable(track, on),
        }
    }

    /// The length the file states, or `None` when it states none (a screen recording, for example).
    pub fn duration(&self) -> Option<i64> {
        match &self.format {
            Format::Mp4(f) => f.duration(),
            Format::Mkv(f) => f.duration(),
        }
    }

    /// The length of the file, found by walking over it when it states none. This reads one small piece per
    /// second or so of video and leaves the reading position alone.
    pub fn measure_duration(&mut self) -> Result<i64, Error> {
        match &mut self.format {
            Format::Mp4(f) => f.measure_duration(),
            Format::Mkv(f) => f.measure_duration(),
        }
    }

    /// Read the next packet of an enabled track into `packet`, reusing its buffer. `Ok(false)` is the end of the
    /// file; a file cut off in the middle ends there too.
    pub fn read(&mut self, packet: &mut Packet) -> Result<bool, Error> {
        match &mut self.format {
            Format::Mp4(f) => f.read(packet),
            Format::Mkv(f) => f.read(packet),
        }
    }

    /// Go to the last key frame at or before `time` of the first enabled video track (or of the first enabled
    /// track when there is no video), and return its time. The caller decodes from there and drops what comes
    /// before `time`. Before the first key frame, it goes to the start.
    pub fn seek(&mut self, time: i64) -> Result<i64, Error> {
        match &mut self.format {
            Format::Mp4(f) => f.seek(time),
            Format::Mkv(f) => f.seek(time),
        }
    }
}

/// The track that `seek` follows: the first enabled video track, else the first enabled track.
fn primary(tracks: &[Track], enabled: impl Fn(usize) -> bool) -> Option<usize> {
    let mut on = (0..tracks.len()).filter(|&i| enabled(i));
    let first = on.clone().next();
    on.find(|&i| matches!(tracks[i].kind, Kind::Video(_))).or(first)
}

#[cfg(test)]
mod tests;
