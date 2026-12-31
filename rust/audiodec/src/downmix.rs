//! Any channel layout to stereo, in integers.
use alloc::vec::Vec;

/// Weights are fractions of this.
const ONE: i32 = 1 << 14;
/// -3 dB, for a speaker heard on both sides or behind.
const LOWER: i32 = 11_585;

/// Speaker bits in the order of the WAVE channel mask, which Symphonia uses too, with the share of each in the
/// left and the right output. The low-frequency channel is left out, as usual in a stereo downmix.
const SPEAKERS: [(i32, i32); 11] = [
    (ONE, 0),           // front left
    (0, ONE),           // front right
    (LOWER, LOWER),     // front centre
    (0, 0),             // low frequency
    (LOWER, 0),         // rear left
    (0, LOWER),         // rear right
    (ONE, 0),           // front left of centre
    (0, ONE),           // front right of centre
    (ONE / 2, ONE / 2), // rear centre
    (LOWER, 0),         // side left
    (0, LOWER),         // side right
];

/// How the channels of a stream become two.
pub struct Downmix {
    channels: usize,
    /// Per channel: share in left and right. Empty when a direct copy does it (one and two channels).
    weights: Vec<(i32, i32)>,
}

impl Downmix {
    /// `mask` has one bit per channel (see [`SPEAKERS`]), or is 0 when the positions are unknown. Then the first
    /// two channels are left and right and the others are dropped.
    pub fn new(channels: usize, mask: u32) -> Downmix {
        if channels <= 2 {
            return Downmix {
                channels,
                weights: Vec::new(),
            };
        }
        let mut weights: Vec<(i32, i32)> = if mask.count_ones() as usize == channels {
            (0..32)
                .filter(|b| mask >> b & 1 == 1)
                .map(|b| *SPEAKERS.get(b).unwrap_or(&(0, 0)))
                .collect()
        } else {
            (0..channels)
                .map(|c| (if c == 0 { ONE } else { 0 }, if c == 1 { ONE } else { 0 }))
                .collect()
        };
        // full scale on every channel must still fit
        let loudest = weights
            .iter()
            .map(|w| w.0)
            .sum::<i32>()
            .max(weights.iter().map(|w| w.1).sum())
            .max(ONE);
        for w in &mut weights {
            *w = (
                (w.0 as i64 * ONE as i64 / loudest as i64) as i32,
                (w.1 as i64 * ONE as i64 / loudest as i64) as i32,
            );
        }
        Downmix { channels, weights }
    }

    /// Appends the interleaved samples `input` to `out` as stereo.
    pub fn apply(&self, input: &[i16], out: &mut Vec<i16>) {
        match self.channels {
            0 => {}
            1 => out.extend(input.iter().flat_map(|&s| [s, s])),
            2 => out.extend_from_slice(input),
            n => out.extend(input.chunks_exact(n).flat_map(|frame| {
                let (mut left, mut right) = (0, 0);
                for (&s, w) in frame.iter().zip(&self.weights) {
                    left += i32::from(s) * w.0;
                    right += i32::from(s) * w.1;
                }
                [(left / ONE) as i16, (right / ONE) as i16]
            })),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn run(channels: usize, mask: u32, input: &[i16]) -> Vec<i16> {
        let mut out = Vec::new();
        Downmix::new(channels, mask).apply(input, &mut out);
        out
    }

    #[test]
    fn mono_and_stereo_are_copied() {
        assert_eq!(run(1, 4, &[1, -2]), [1, 1, -2, -2]);
        assert_eq!(run(2, 3, &[1, -2]), [1, -2]);
    }

    #[test]
    fn surround_never_overflows_and_keeps_sides_apart() {
        let loud = run(6, 0x3f, &[i16::MIN; 6]);
        assert!(loud.iter().all(|&s| s <= -32_700), "{loud:?}");
        assert_eq!(run(6, 0x3f, &[0, 0, 0, i16::MAX, 0, 0]), [0, 0]);
        let left = run(6, 0x3f, &[10_000, 0, 0, 0, 10_000, 0]);
        assert!(left[0] > 5_000 && left[1] == 0);
    }

    #[test]
    fn unknown_positions_use_the_first_two() {
        assert_eq!(run(4, 0, &[5, 6, 7, 8]), [5, 6]);
    }
}
