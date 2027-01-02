//! Audio decoding for MeoOS apps. MP3, FLAC, Vorbis, Opus and WAV become 16-bit interleaved stereo, the
//! format `/dev/dsp` takes. The crate has no OS calls: it builds for the host (`cargo test`) and for MeoOS
//! unchanged. Design, limits, licences and measurements are in docs/apps/audio-decoding.md.
//!
//! | Type | For |
//! |---|---|
//! | [`AudioFile`] | an audio file: finds the format, reads tags, decodes, seeks, cuts encoder padding |
//! | [`describe`] | only the tags and the length of an audio file |
//! | [`Decoder`] | packets that another reader took out of its container (video files, `.m4a`) |
//!
//! Neither changes the sample rate: the system mixer does that.
//!
//! Input is untrusted. Damaged data gives an [`Error`] or silence, never a panic that the tests could find; an
//! app that scans many files should still do it in a process of its own.
#![cfg_attr(not(test), no_std)]
#![deny(unsafe_code)]

extern crate alloc;

mod decoder;
mod downmix;
mod file;
mod opus;
mod opus_head;
mod tags;

pub use decoder::Decoder;
pub use file::{describe, AudioFile, Chunk, Info, Source};
pub use tags::{Cover, Tags};

/// Channels of the output: always left, right.
pub const OUT_CHANNELS: usize = 2;
/// Largest cover picture that is returned; a bigger one is left out.
pub const MAX_COVER_BYTES: usize = 8 * 1024 * 1024;
/// Longest text kept of one tag, in bytes.
pub const MAX_TAG_BYTES: usize = 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Codec {
    Mp3,
    Aac,
    Flac,
    Vorbis,
    Opus,
    /// Uncompressed samples. Only [`AudioFile`] reads them (WAV).
    Pcm,
}

impl Codec {
    /// Whether there is a decoder for it. There is none for AAC: a file with it is still described where its
    /// container says enough, and not played.
    pub fn supported(self) -> bool {
        self != Codec::Aac
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// The file or codec is not one this crate reads, or uses a feature it does not have.
    Unsupported,
    /// The data breaks the rules of its format.
    Damaged,
    /// The [`Source`] reported an error.
    Io,
    /// The source cannot move to the asked position.
    CannotSeek,
}

impl core::fmt::Display for Error {
    fn fmt(&self, f: &mut core::fmt::Formatter) -> core::fmt::Result {
        f.write_str(match self {
            Error::Unsupported => "unsupported audio format",
            Error::Damaged => "damaged audio data",
            Error::Io => "cannot read the file",
            Error::CannotSeek => "cannot move to this position",
        })
    }
}

impl core::error::Error for Error {}

impl From<symphonia_core::errors::Error> for Error {
    fn from(e: symphonia_core::errors::Error) -> Error {
        use symphonia_core::errors::Error as E;
        match e {
            // Symphonia also reports the end of the data as an I/O error; file.rs marks a failing Source
            E::IoError(e) if e.kind() == file::SOURCE_FAILED => Error::Io,
            E::IoError(_) | E::DecodeError(_) | E::LimitError(_) | E::ResetRequired => Error::Damaged,
            E::SeekError(_) => Error::CannotSeek,
            _ => Error::Unsupported,
        }
    }
}
