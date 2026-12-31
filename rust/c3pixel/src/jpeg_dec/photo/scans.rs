//! Files with more than one scan, progressive ones among them: the coefficients of the whole picture are
//! collected scan by scan and turned into pixels at the end.

use super::{File, Output, Restart, Shrink};
use crate::frame::Image;
use crate::jpeg_dec::{Bits, Component, Header, Huffman, ZIGZAG};
use crate::picture::Error;
use alloc::vec::Vec;

/// The coefficients of the whole picture, in blocks of 64 (row-major, not yet multiplied by the table).
pub(super) struct Coefs {
    plane: [Vec<i16>; 3],
    /// Blocks per row and rows of blocks of each plane, whole MCUs.
    size: [(usize, usize); 3],
}

impl Coefs {
    pub(super) fn new(h: &Header) -> Result<Coefs, Error> {
        let (hmax, vmax) = h.max_sampling();
        let (mx, my) = (h.width.div_ceil(8 * hmax), h.height.div_ceil(8 * vmax));
        let mut c = Coefs { plane: [Vec::new(), Vec::new(), Vec::new()], size: [(0, 0); 3] };
        for (i, comp) in h.comp[..h.ncomp].iter().enumerate() {
            c.size[i] = (mx * comp.h, my * comp.v);
            let n = c.size[i].0 * c.size[i].1 * 64;
            c.plane[i].try_reserve_exact(n).map_err(|_| Error::TooLarge)?;
            c.plane[i].resize(n, 0);
        }
        Ok(c)
    }

    fn block(&mut self, ci: usize, bx: usize, by: usize) -> &mut [i16] {
        let at = (by * self.size[ci].0 + bx) * 64;
        &mut self.plane[ci][at..at + 64]
    }

    pub(super) fn render(self, f: &File, shrink: Shrink) -> Result<Image, Error> {
        let mut out = Output::new(f, shrink)?;
        for c in &f.h.comp[..f.h.ncomp] {
            if !f.h.quant_set[c.quant] {
                return Err(Error::Invalid);
            }
        }
        // The tables are stored in zigzag order.
        let mut quant = [[0i32; 64]; 4];
        for (q, zz) in quant.iter_mut().zip(&f.h.quant) {
            for (k, v) in zz.iter().enumerate() {
                q[usize::from(ZIGZAG[k])] = i32::from(*v);
            }
        }
        for my in 0..out.mcus_y {
            for (ci, c) in f.h.comp[..f.h.ncomp].iter().enumerate() {
                let q = &quant[c.quant];
                let bw = self.size[ci].0;
                for by in 0..c.v {
                    let row = &self.plane[ci][(my * c.v + by) * bw * 64..][..bw * 64];
                    for (bx, b) in row.chunks_exact(64).enumerate() {
                        let coef = core::array::from_fn(|i| (i32::from(b[i]) * q[i]).clamp(-2047, 2047));
                        let flat = b[1..].iter().all(|v| *v == 0);
                        out.block(ci, bx, by, &coef, flat);
                    }
                }
            }
            out.finish_row();
        }
        Ok(out.image)
    }
}

/// One scan of a file that has several.
pub(super) struct Scan {
    /// Index of each component in the scan, with its DC and AC table.
    comps: [(usize, usize, usize); 3],
    n: usize,
    /// First and last coefficient, in zigzag order.
    from: usize,
    to: usize,
    /// The scan refines values that an earlier one brought.
    refine: bool,
    /// Bits of the values that are still missing after this scan.
    low: u32,
}

impl Scan {
    pub(super) fn parse(f: &File, b: &[u8]) -> Result<Scan, Error> {
        let n = usize::from(*b.first().ok_or(Error::Invalid)?);
        if !(1..=f.h.ncomp).contains(&n) || b.len() != 4 + 2 * n {
            return Err(Error::Invalid);
        }
        let mut comps = [(0, 0, 0); 3];
        for (slot, spec) in comps.iter_mut().zip(b[1..1 + 2 * n].chunks_exact(2)) {
            let i = f.h.comp[..f.h.ncomp].iter().position(|c| c.id == spec[0]).ok_or(Error::Invalid)?;
            *slot = (i, usize::from(spec[1] >> 4), usize::from(spec[1] & 15));
            if slot.1 > 3 || slot.2 > 3 {
                return Err(Error::Invalid);
            }
        }
        let (from, to, high, low) = match b[1 + 2 * n..] {
            [s, e, a] => (usize::from(s), usize::from(e), a >> 4, u32::from(a & 15)),
            _ => return Err(Error::Invalid),
        };
        let good = if f.progressive {
            low <= 13 && if from == 0 { to == 0 } else { n == 1 && from <= to && to < 64 }
        } else {
            (from, to, high, low) == (0, 63, 0, 0)
        };
        if !good {
            return Err(Error::Invalid);
        }
        Ok(Scan { comps, n, from, to, refine: high != 0, low })
    }

    /// Decode the scan into `coefs`. Returns where its data ends.
    pub(super) fn run(&self, f: &File, coefs: &mut Coefs) -> Result<usize, Error> {
        let h = &f.h;
        let mut bits = f.bits();
        let mut restart = Restart::new(h.restart);
        let mut state = State { pred: [0; 3], blank: 0 };
        let (hmax, vmax) = h.max_sampling();
        // A scan with one component has just the blocks that hold pixels, one after the other; otherwise the
        // blocks of an MCU stand together.
        let single = self.n == 1;
        let (units_x, units_y) = if single {
            let c = &h.comp[self.comps[0].0];
            ((h.width * c.h).div_ceil(8 * hmax), (h.height * c.v).div_ceil(8 * vmax))
        } else {
            (h.width.div_ceil(8 * hmax), h.height.div_ceil(8 * vmax))
        };
        for uy in 0..units_y {
            for ux in 0..units_x {
                if restart.due() {
                    bits.restart()?;
                    state = State { pred: [0; 3], blank: 0 };
                }
                for (slot, &(ci, dc, ac)) in self.comps[..self.n].iter().enumerate() {
                    let Component { h: ch, v: cv, .. } =
                        if single { Component { h: 1, v: 1, ..h.comp[ci] } } else { h.comp[ci] };
                    for by in 0..cv {
                        for bx in 0..ch {
                            let block = coefs.block(ci, ux * ch + bx, uy * cv + by);
                            self.block(
                                &mut bits,
                                &mut state,
                                slot,
                                block,
                                h.dc[dc].as_deref(),
                                h.ac[ac].as_deref(),
                                f,
                            )?;
                        }
                    }
                }
                if bits.real < 0 {
                    return Err(Error::Invalid);
                }
            }
        }
        Ok(bits.pos)
    }

    #[allow(clippy::too_many_arguments)]
    fn block(
        &self,
        bits: &mut Bits,
        state: &mut State,
        slot: usize,
        out: &mut [i16],
        dc: Option<&Huffman>,
        ac: Option<&Huffman>,
        f: &File,
    ) -> Result<(), Error> {
        if !f.progressive {
            let (Some(dc), Some(ac)) = (dc, ac) else { return Err(Error::Invalid) };
            let mut coef = [0i32; 64];
            bits.block(&mut coef, &[1; 64], &mut state.pred[slot], dc, ac)?;
            out.iter_mut().zip(coef).for_each(|(o, c)| *o = c as i16);
            return Ok(());
        }
        match (self.from, self.refine) {
            (0, false) => {
                let size = u32::from(bits.symbol(dc.ok_or(Error::Invalid)?)?);
                if size > 11 {
                    return Err(Error::Invalid);
                }
                state.pred[slot] = (state.pred[slot] + bits.value(size)).clamp(-2048, 2047);
                out[0] = clamp16(state.pred[slot] << self.low);
            }
            (0, true) => {
                if bit(bits) {
                    out[0] |= 1 << self.low;
                }
            }
            (_, false) => self.first_ac(bits, state, out, ac.ok_or(Error::Invalid)?)?,
            (_, true) => self.refine_ac(bits, state, out, ac.ok_or(Error::Invalid)?)?,
        }
        Ok(())
    }

    fn first_ac(&self, bits: &mut Bits, state: &mut State, out: &mut [i16], ac: &Huffman) -> Result<(), Error> {
        if state.blank > 0 {
            state.blank -= 1;
            return Ok(());
        }
        let mut k = self.from;
        while k <= self.to {
            let rs = bits.symbol(ac)?;
            let (run, size) = (rs >> 4, u32::from(rs & 15));
            if size == 0 {
                if run < 15 {
                    state.blank = blanks(bits, run) - 1;
                    break;
                }
                k += 16;
                continue;
            }
            k += usize::from(run);
            if k > self.to {
                return Err(Error::Invalid);
            }
            out[usize::from(ZIGZAG[k])] = clamp16(bits.value(size) << self.low);
            k += 1;
        }
        Ok(())
    }

    /// Add one bit to every value that is not zero, and bring in values that become not zero with this bit.
    fn refine_ac(&self, bits: &mut Bits, state: &mut State, out: &mut [i16], ac: &Huffman) -> Result<(), Error> {
        let one = 1i16 << self.low;
        let mut k = self.from;
        while state.blank == 0 && k <= self.to {
            let rs = bits.symbol(ac)?;
            let mut run = rs >> 4;
            let new = match rs & 15 {
                0 if run < 15 => {
                    state.blank = blanks(bits, run);
                    break;
                }
                0 => 0,
                1 if bit(bits) => one,
                1 => -one,
                _ => return Err(Error::Invalid),
            };
            // Step over `run` zeros; values on the way get their bit.
            while k <= self.to {
                let v = &mut out[usize::from(ZIGZAG[k])];
                k += 1;
                if *v != 0 {
                    refine(bits, v, one);
                } else if run == 0 {
                    *v = new;
                    break;
                } else {
                    run -= 1;
                }
            }
        }
        if state.blank > 0 {
            for z in &ZIGZAG[k..=self.to] {
                let v = &mut out[usize::from(*z)];
                if *v != 0 {
                    refine(bits, v, one);
                }
            }
            state.blank -= 1;
        }
        Ok(())
    }
}

/// What carries over from block to block.
struct State {
    pred: [i32; 3],
    /// Blocks that bring nothing new, this one included.
    blank: u32,
}

/// Length of a run of blocks without new values.
fn blanks(bits: &mut Bits, run: u8) -> u32 {
    (1 << run) + bits.take(u32::from(run)) as u32
}

fn refine(bits: &mut Bits, v: &mut i16, one: i16) {
    if bit(bits) && *v & one == 0 {
        *v = v.saturating_add(if *v > 0 { one } else { -one });
    }
}

fn bit(bits: &mut Bits) -> bool {
    if bits.n == 0 {
        bits.fill();
    }
    bits.take(1) != 0
}

fn clamp16(v: i32) -> i16 {
    v.clamp(-32767, 32767) as i16
}
