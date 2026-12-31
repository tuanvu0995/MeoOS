//! Safe wrapper of libopus' decoder (third_party/opus, built by build.rs). The only unsafe code of the crate.
//!
//! libopus never allocates here: the decoder lives in a buffer that this wrapper owns.
#![allow(unsafe_code)]
use alloc::vec;
use alloc::vec::Vec;
use core::ffi::{c_int, c_void};

use crate::opus_head::{OpusHead, OPUS_RATE};
use crate::{Error, OUT_CHANNELS};

/// 120 ms, the longest packet the format allows.
const MAX_FRAMES: usize = 5_760;
const OPUS_RESET_STATE: c_int = 4028;
const OPUS_SET_GAIN: c_int = 4034;

extern "C" {
    fn opus_decoder_get_size(channels: c_int) -> c_int;
    fn opus_decoder_init(st: *mut c_void, rate: i32, channels: c_int) -> c_int;
    fn opus_decode(st: *mut c_void, data: *const u8, len: i32, pcm: *mut i16, frames: c_int, fec: c_int) -> c_int;
    fn opus_decoder_ctl(st: *mut c_void, request: c_int, ...) -> c_int;
}

pub struct Opus {
    /// `OpusDecoder`, in words of 8 bytes for its alignment. It holds offsets, no pointers into itself.
    state: Vec<u64>,
    pcm: Vec<i16>,
}

impl Opus {
    pub fn new(head: &OpusHead) -> Result<Opus, Error> {
        // SAFETY: a pure function of its argument
        let size = unsafe { opus_decoder_get_size(OUT_CHANNELS as c_int) };
        let mut opus = Opus {
            state: vec![0; (size as usize).div_ceil(8)],
            pcm: vec![0; MAX_FRAMES * OUT_CHANNELS],
        };
        // SAFETY: `state` has the size libopus asked for and is aligned to 8 bytes. A mono stream is decoded to
        // both channels by libopus itself.
        let err = unsafe { opus_decoder_init(opus.ptr(), OPUS_RATE as i32, OUT_CHANNELS as c_int) };
        if err != 0 {
            return Err(Error::Unsupported);
        }
        // SAFETY: the state was initialised above; this request takes one int
        unsafe { opus_decoder_ctl(opus.ptr(), OPUS_SET_GAIN, c_int::from(head.gain)) };
        Ok(opus)
    }

    fn ptr(&mut self) -> *mut c_void {
        self.state.as_mut_ptr().cast()
    }

    pub fn reset(&mut self) {
        // SAFETY: the state was initialised in `new`; this request takes no argument
        unsafe { opus_decoder_ctl(self.ptr(), OPUS_RESET_STATE) };
    }

    /// Decodes one packet to interleaved stereo.
    pub fn decode(&mut self, packet: &[u8]) -> Result<&[i16], Error> {
        // an empty packet would mean "conceal a lost one" to libopus
        if packet.is_empty() || packet.len() > i32::MAX as usize {
            return Err(Error::Damaged);
        }
        let state = self.ptr();
        // SAFETY: the state was initialised in `new`, `packet` is readable for its length, and `pcm` has room for
        // MAX_FRAMES frames of two channels
        let frames = unsafe {
            opus_decode(
                state,
                packet.as_ptr(),
                packet.len() as i32,
                self.pcm.as_mut_ptr(),
                MAX_FRAMES as c_int,
                0,
            )
        };
        if frames < 0 {
            return Err(Error::Damaged);
        }
        Ok(&self.pcm[..frames as usize * OUT_CHANNELS])
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const HEAD: [u8; 19] = *b"OpusHead\x01\x02\x38\x01\x80\xbb\0\0\0\0\0";

    #[test]
    fn header_is_checked() {
        assert_eq!(OpusHead::parse(&HEAD).unwrap().pre_skip, 312);
        assert_eq!(OpusHead::parse(&HEAD[..18]).err(), Some(Error::Damaged));
        let mut surround = HEAD;
        surround[18] = 1;
        assert_eq!(OpusHead::parse(&surround).err(), Some(Error::Unsupported));
    }

    #[test]
    fn random_packets_return() {
        let mut opus = Opus::new(&OpusHead::parse(&HEAD).unwrap()).unwrap();
        let mut x = 0x9e37_79b9_7f4a_7c15u64;
        let mut packet = vec![0u8; 1500];
        for round in 0..20_000 {
            for b in &mut packet {
                x ^= x << 13;
                x ^= x >> 7;
                x ^= x << 17;
                *b = x as u8;
            }
            let len = (x >> 32) as usize % if round % 2 == 0 { 40 } else { packet.len() + 1 };
            let _ = opus.decode(&packet[..len]);
            if round % 1000 == 0 {
                opus.reset();
            }
        }
    }
}
