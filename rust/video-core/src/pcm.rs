//! Uncompressed sound, as QuickTime files have it: 8, 16 or 24 bit integers of either byte order, to 16-bit stereo.

use crate::sound::DecodeSound;
use alloc::vec::Vec;
use c3container::PcmFormat;

/// A "decoder" for uncompressed sound.
pub struct Pcm {
    format: PcmFormat,
    rate: u32,
    channels: usize,
}

impl Pcm {
    /// `None` for a layout that is not read: floating point, or another width.
    pub fn new(format: PcmFormat, rate: u32, channels: u16) -> Option<Pcm> {
        let known = !format.float && matches!(format.bits, 8 | 16 | 24);
        (known && rate > 0 && channels > 0).then_some(Pcm { format, rate, channels: usize::from(channels) })
    }

    /// The 16 most significant bits of one sample.
    fn sample(&self, bytes: &[u8]) -> i16 {
        match (bytes, self.format.big_endian) {
            (&[b], _) => {
                let b = if self.format.signed { b } else { b ^ 0x80 };
                i16::from_le_bytes([0, b])
            }
            (&[lo, hi], false) | (&[hi, lo], true) | (&[_, lo, hi], false) | (&[hi, lo, _], true) => {
                i16::from_le_bytes([lo, hi])
            }
            _ => 0,
        }
    }
}

impl DecodeSound for Pcm {
    fn rate(&self) -> u32 {
        self.rate
    }

    fn preroll(&self) -> u32 {
        0
    }

    fn flush(&mut self) {}

    /// Of more than two channels the first two are kept, which are left and right.
    fn decode(&mut self, packet: &[u8], out: &mut Vec<i16>) {
        let width = usize::from(self.format.bits / 8);
        for frame in packet.chunks_exact(width * self.channels) {
            let left = self.sample(&frame[..width]);
            let right = if self.channels > 1 { self.sample(&frame[width..2 * width]) } else { left };
            out.extend_from_slice(&[left, right]);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn convert(bits: u8, big_endian: bool, signed: bool, channels: u16, bytes: &[u8]) -> Vec<i16> {
        let format = PcmFormat { bits, float: false, big_endian, signed };
        let mut out = Vec::new();
        Pcm::new(format, 48_000, channels).unwrap().decode(bytes, &mut out);
        out
    }

    #[test]
    fn sixteen_bits_of_both_orders() {
        assert_eq!(convert(16, false, true, 2, &[0x34, 0x12, 0x00, 0x80]), [0x1234, i16::MIN]);
        assert_eq!(convert(16, true, true, 2, &[0x12, 0x34, 0x80, 0x00]), [0x1234, i16::MIN]);
    }

    #[test]
    fn twenty_four_bits_keep_the_upper_sixteen() {
        assert_eq!(convert(24, false, true, 1, &[0xff, 0x34, 0x12]), [0x1234, 0x1234]);
        assert_eq!(convert(24, true, true, 1, &[0x12, 0x34, 0xff]), [0x1234, 0x1234]);
        assert_eq!(convert(24, false, true, 1, &[0, 0, 0x80]), [i16::MIN, i16::MIN]);
    }

    #[test]
    fn eight_bits_signed_and_unsigned() {
        assert_eq!(convert(8, false, true, 2, &[0x7f, 0x80]), [0x7f00, i16::MIN]);
        assert_eq!(convert(8, false, false, 2, &[0x80, 0x00]), [0, i16::MIN]);
    }

    #[test]
    fn more_channels_and_cut_frames() {
        // 5.1: front left and right, then four more; half a frame at the end is left out
        let six = [1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6, 0, 9, 9];
        assert_eq!(convert(16, false, true, 6, &six), [1, 2]);
        assert!(Pcm::new(PcmFormat { bits: 32, float: true, big_endian: false, signed: true }, 48_000, 2).is_none());
    }
}
