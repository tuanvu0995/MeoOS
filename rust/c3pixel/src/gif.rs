//! GIF decoder, one frame at a time, for still and animated files.
//!
//! **The input is untrusted**: the canvas is checked against the caller's limits, a frame may not be larger
//! than the canvas allows, and the work for a frame is bounded by its size and its data.

use crate::frame::{Image, Rect};
use crate::picture::{alloc_pixels, Error, Limits, Picture};
use alloc::boxed::Box;
use alloc::vec::Vec;

/// What happens to a frame's area before the next frame is drawn.
#[derive(Clone, Copy, PartialEq)]
enum Dispose {
    Keep,
    Clear,
    /// Back to what was there before the frame.
    Restore,
}

pub struct Decoder<'a> {
    data: &'a [u8],
    pos: usize,
    palette: &'a [u8],
    canvas: Picture,
    /// Area and treatment of the last frame, and the pixels under it when they have to come back.
    last: Option<(Rect, Dispose)>,
    saved: Vec<u32>,
    /// None: play once. 0: for ever. Known after the first frame.
    repeat: Option<u16>,
}

/// Width and height, from the header only.
pub fn dimensions(data: &[u8]) -> Result<(usize, usize), Error> {
    match data.get(..10) {
        Some(h) if h.starts_with(b"GIF87a") || h.starts_with(b"GIF89a") => Ok((le16(&h[6..]), le16(&h[8..]))),
        _ => Err(Error::Invalid),
    }
}

fn le16(b: &[u8]) -> usize {
    usize::from(u16::from_le_bytes([b[0], b[1]]))
}

impl<'a> Decoder<'a> {
    pub fn new(data: &'a [u8], limits: &Limits) -> Result<Decoder<'a>, Error> {
        let (width, height) = dimensions(data)?;
        let n = limits.check(width, height)?;
        let mut d = Decoder {
            data,
            pos: 10,
            palette: &[],
            canvas: Picture { image: Image { px: alloc_pixels(n, 0)?, width, height }, alpha: true },
            last: None,
            saved: Vec::new(),
            repeat: None,
        };
        let flags = d.take(3)?[0];
        d.palette = d.colours(flags)?;
        Ok(d)
    }

    fn take(&mut self, n: usize) -> Result<&'a [u8], Error> {
        let s = self.data.get(self.pos..self.pos + n).ok_or(Error::Invalid)?;
        self.pos += n;
        Ok(s)
    }

    /// The colour table that `flags` announces; empty when there is none.
    fn colours(&mut self, flags: u8) -> Result<&'a [u8], Error> {
        self.take(if flags & 0x80 != 0 { 3 << ((flags & 7) + 1) } else { 0 })
    }

    /// The next data block; None at the end of the chain.
    fn block(&mut self) -> Result<Option<&'a [u8]>, Error> {
        let n = usize::from(self.take(1)?[0]);
        Ok(if n == 0 { None } else { Some(self.take(n)?) })
    }

    /// The canvas as the last frame left it.
    pub fn picture(&self) -> &Picture {
        &self.canvas
    }

    pub fn into_picture(self) -> Picture {
        self.canvas
    }

    /// How often the animation runs again after the first time: None = not at all, 0 = for ever. Known once
    /// the first frame has been read.
    pub fn repeat(&self) -> Option<u16> {
        self.repeat
    }

    /// Draw the next frame on the canvas. Returns how long to show it, in hundredths of a second, or None
    /// after the last frame.
    pub fn next_frame(&mut self) -> Result<Option<u16>, Error> {
        let (mut delay, mut hidden, mut dispose) = (0, None, Dispose::Keep);
        loop {
            // Files without the end mark exist.
            let Some(&kind) = self.data.get(self.pos) else { return Ok(None) };
            self.pos += 1;
            match kind {
                0x3B => return Ok(None),
                0x21 => {
                    let label = self.take(1)?[0];
                    let first = self.block()?;
                    match (label, first) {
                        (0xF9, Some(&[flags, d0, d1, index])) => {
                            delay = u16::from_le_bytes([d0, d1]);
                            hidden = (flags & 1 != 0).then_some(index);
                            dispose = match flags >> 2 & 7 {
                                2 => Dispose::Clear,
                                3 => Dispose::Restore,
                                _ => Dispose::Keep,
                            };
                        }
                        (0xFF, Some(b"NETSCAPE2.0")) => {
                            if let Some(&[1, n0, n1]) = self.block()? {
                                self.repeat = Some(u16::from_le_bytes([n0, n1]));
                            } else {
                                continue;
                            }
                        }
                        (_, None) => continue,
                        _ => {}
                    }
                    while self.block()?.is_some() {}
                }
                0x2C => {
                    self.image(hidden, dispose)?;
                    return Ok(Some(delay));
                }
                _ => return Err(Error::Invalid),
            }
        }
    }

    fn image(&mut self, hidden: Option<u8>, dispose: Dispose) -> Result<(), Error> {
        let h = self.take(9)?;
        let (x, y, w, hh, flags) = (le16(h), le16(&h[2..]), le16(&h[4..]), le16(&h[6..]), h[8]);
        let local = self.colours(flags)?;
        let palette = if local.is_empty() { self.palette } else { local };
        let bits = self.take(1)?[0];
        if w == 0 || hh == 0 || !(1..=11).contains(&bits) {
            return Err(Error::Invalid);
        }
        self.undo_last();
        let (cw, ch) = (self.canvas.width(), self.canvas.height());
        let area = Rect::new(x as i32, y as i32, w as i32, hh as i32);
        let visible = area.clip_to(cw as i32, ch as i32).unwrap_or(Rect::new(0, 0, 0, 0));
        if dispose == Dispose::Restore {
            self.saved = self.canvas.crop(visible).map(|p| p.image.px).unwrap_or_default();
        }
        self.last = Some((visible, dispose));

        let mut lzw = Lzw::new(bits);
        let (mut col, mut line, mut pass) = (0usize, 0usize, 0usize);
        const START: [usize; 4] = [0, 4, 2, 1];
        const STEP: [usize; 4] = [8, 8, 4, 2];
        let interlaced = flags & 0x40 != 0;
        while let Some(block) = self.block()? {
            let px = &mut self.canvas.image.px;
            lzw.feed(block, |index| {
                if line >= hh {
                    return false;
                }
                let (cx, cy) = (x + col, y + line);
                if cx < cw && cy < ch && hidden != Some(index) {
                    if let Some(c) = palette.get(usize::from(index) * 3..usize::from(index) * 3 + 3) {
                        px[cy * cw + cx] = u32::from_be_bytes([0xFF, c[0], c[1], c[2]]);
                    }
                }
                col += 1;
                if col == w {
                    col = 0;
                    line += if interlaced { STEP[pass] } else { 1 };
                    while interlaced && line >= hh && pass < 3 {
                        pass += 1;
                        line = START[pass];
                    }
                }
                true
            })?;
        }
        Ok(())
    }

    /// Carry out what the last frame asked for.
    fn undo_last(&mut self) {
        let Some((r, dispose)) = self.last.take() else { return };
        if dispose == Dispose::Keep || r.is_empty() {
            return;
        }
        let (x, w, cw) = (r.x as usize, r.w as usize, self.canvas.width());
        for i in 0..r.h as usize {
            let at = (r.y as usize + i) * cw + x;
            let row = &mut self.canvas.image.px[at..at + w];
            match self.saved.get(i * w..(i + 1) * w) {
                Some(old) if dispose == Dispose::Restore => row.copy_from_slice(old),
                _ => row.fill(0),
            }
        }
        self.saved = Vec::new();
    }
}

const NONE: u16 = u16::MAX;

/// The LZW decompressor. A code stands for the string of its `prefix` plus one byte.
struct Lzw {
    min: u32,
    width: u32,
    next: usize,
    prev: u16,
    first: u8,
    acc: u32,
    have: u32,
    ended: bool,
    prefix: Box<[u16; 4096]>,
    suffix: Box<[u8; 4096]>,
    stack: Vec<u8>,
}

impl Lzw {
    fn new(min: u8) -> Lzw {
        let min = u32::from(min);
        Lzw {
            min,
            width: min + 1,
            next: (1 << min) + 2,
            prev: NONE,
            first: 0,
            acc: 0,
            have: 0,
            ended: false,
            prefix: Box::new([0; 4096]),
            suffix: Box::new([0; 4096]),
            stack: Vec::with_capacity(4096),
        }
    }

    /// Unpack a block; `out` gets each value and returns false when it needs no more.
    fn feed(&mut self, block: &[u8], mut out: impl FnMut(u8) -> bool) -> Result<(), Error> {
        let clear = 1u16 << self.min;
        for &b in block {
            if self.ended {
                return Ok(());
            }
            self.acc |= u32::from(b) << self.have;
            self.have += 8;
            while self.have >= self.width && !self.ended {
                let code = (self.acc & ((1 << self.width) - 1)) as u16;
                self.acc >>= self.width;
                self.have -= self.width;
                if code == clear {
                    (self.width, self.next, self.prev) = (self.min + 1, usize::from(clear) + 2, NONE);
                } else if code == clear + 1 {
                    self.ended = true;
                } else {
                    self.string(code, clear)?;
                    while let Some(v) = self.stack.pop() {
                        if !out(v) {
                            self.ended = true;
                            self.stack.clear();
                        }
                    }
                }
            }
        }
        Ok(())
    }

    /// Put the string of `code` on the stack, last byte first, and learn the next string.
    fn string(&mut self, code: u16, clear: u16) -> Result<(), Error> {
        let mut c = code;
        if usize::from(code) >= self.next {
            // The one code that may be used before it is known: the last string plus its own first byte.
            if usize::from(code) != self.next || self.prev == NONE {
                return Err(Error::Invalid);
            }
            self.stack.push(self.first);
            c = self.prev;
        }
        // Every prefix is an older code than its string, so this ends.
        while c > clear {
            self.stack.push(self.suffix[usize::from(c)]);
            c = self.prefix[usize::from(c)];
        }
        self.first = c as u8;
        self.stack.push(self.first);
        if self.prev != NONE && self.next < 4096 {
            (self.prefix[self.next], self.suffix[self.next]) = (self.prev, self.first);
            self.next += 1;
            if self.next == 1 << self.width && self.width < 12 {
                self.width += 1;
            }
        }
        self.prev = code;
        Ok(())
    }
}
