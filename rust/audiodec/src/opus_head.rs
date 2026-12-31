//! The setup data of an Opus stream. Apart from the decoder, because reading only the tags of a file needs it too.
use crate::Error;

/// Opus always decodes at this rate.
pub const OPUS_RATE: u32 = 48_000;

pub struct OpusHead {
    pub channels: u32,
    /// Frames at the start of the stream that are not part of the music.
    pub pre_skip: u32,
    /// In 1/256 dB.
    pub gain: i16,
}

impl OpusHead {
    /// `head` is the identification header, starting with "OpusHead" (RFC 7845, 5.1).
    pub fn parse(head: &[u8]) -> Result<OpusHead, Error> {
        if head.len() < 19 || !head.starts_with(b"OpusHead") {
            return Err(Error::Damaged);
        }
        // version 0.x, and mapping family 0: one or two channels in one stream
        if head[8] >> 4 != 0 || head[18] != 0 || !(1..=2).contains(&head[9]) {
            return Err(Error::Unsupported);
        }
        Ok(OpusHead {
            channels: u32::from(head[9]),
            pre_skip: u32::from(u16::from_le_bytes([head[10], head[11]])),
            gain: i16::from_le_bytes([head[16], head[17]]),
        })
    }
}
