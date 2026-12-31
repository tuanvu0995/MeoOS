//! Reading the embedded TrueType font: the glyph of a character, and a copy that holds only the outlines of the
//! glyphs one file uses. The font is built into the program (tools/genprintfont.py made it), so it is trusted;
//! a table that is short still gives `None`, never a panic.

use alloc::vec::Vec;

fn u16_at(data: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_be_bytes(data.get(at..at + 2)?.try_into().ok()?))
}

fn u32_at(data: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_be_bytes(data.get(at..at + 4)?.try_into().ok()?))
}

/// The numbers a PDF file says about the font, in thousandths of its size.
pub struct Metrics {
    pub bbox: [i32; 4],
    pub ascent: i32,
    pub descent: i32,
    /// The width of every glyph: the font is of fixed width.
    pub advance: i32,
}

pub struct Font<'a> {
    data: &'a [u8],
}

impl<'a> Font<'a> {
    pub fn new(data: &'a [u8]) -> Font<'a> {
        Font { data }
    }

    fn table(&self, tag: &[u8; 4]) -> Option<&'a [u8]> {
        let count = usize::from(u16_at(self.data, 4)?);
        let entry = (0..count).map(|i| 12 + i * 16).find(|&at| self.data.get(at..at + 4) == Some(tag))?;
        let (from, len) = (u32_at(self.data, entry + 8)? as usize, u32_at(self.data, entry + 12)? as usize);
        self.data.get(from..from.checked_add(len)?)
    }

    /// The glyph of `c`; `None` when the font has none.
    pub fn glyph(&self, c: char) -> Option<u16> {
        let cp = u16::try_from(u32::from(c)).ok()?;
        let cmap = self.table(b"cmap")?;
        let count = usize::from(u16_at(cmap, 2)?);
        // the segmented table of the basic plane (format 4)
        let at = (0..count)
            .filter_map(|i| u32_at(cmap, 8 + i * 8).map(|o| o as usize))
            .find(|&o| u16_at(cmap, o) == Some(4))?;
        let segments = usize::from(u16_at(cmap, at + 6)?) / 2;
        let ends = at + 14;
        let starts = ends + segments * 2 + 2;
        let deltas = starts + segments * 2;
        let offsets = deltas + segments * 2;
        let i = (0..segments).find(|i| u16_at(cmap, ends + i * 2).is_some_and(|end| end >= cp))?;
        let start = u16_at(cmap, starts + i * 2)?;
        if start > cp {
            return None;
        }
        let delta = u16_at(cmap, deltas + i * 2)?;
        let offset = usize::from(u16_at(cmap, offsets + i * 2)?);
        let glyph = if offset == 0 {
            cp.wrapping_add(delta)
        } else {
            match u16_at(cmap, offsets + i * 2 + offset + usize::from(cp - start) * 2)? {
                0 => 0,
                g => g.wrapping_add(delta),
            }
        };
        (glyph != 0).then_some(glyph)
    }

    pub fn metrics(&self) -> Option<Metrics> {
        let (head, hhea, hmtx) = (self.table(b"head")?, self.table(b"hhea")?, self.table(b"hmtx")?);
        let em = i32::from(u16_at(head, 18)?).max(1);
        let signed = |table: &[u8], at: usize| u16_at(table, at).map(|v| i32::from(v as i16) * 1000 / em);
        Some(Metrics {
            bbox: [signed(head, 36)?, signed(head, 38)?, signed(head, 40)?, signed(head, 42)?],
            ascent: signed(hhea, 4)?,
            descent: signed(hhea, 6)?,
            advance: i32::from(u16_at(hmtx, 0)?) * 1000 / em,
        })
    }

    /// A font with the outlines of `used` glyphs (and of the glyphs they are made of) and no others. Glyph
    /// numbers stay as they are, so text written with the whole font's numbers is right for this one.
    pub fn subset(&self, used: &[u16]) -> Option<Vec<u8>> {
        let (head, loca, glyf) = (self.table(b"head")?, self.table(b"loca")?, self.table(b"glyf")?);
        let count = usize::from(u16_at(self.table(b"maxp")?, 4)?);
        let long = u16_at(head, 50)? == 1;
        let offset = |i: usize| match long {
            true => u32_at(loca, i * 4).map(|v| v as usize),
            false => u16_at(loca, i * 2).map(|v| usize::from(v) * 2),
        };
        let outline = |i: usize| glyf.get(offset(i)?..offset(i + 1)?);

        let mut keep = alloc::vec![false; count];
        let mut wanted: Vec<u16> = core::iter::once(0).chain(used.iter().copied()).collect();
        while let Some(g) = wanted.pop() {
            let Some(mark) = keep.get_mut(usize::from(g)) else { continue };
            if core::mem::replace(mark, true) {
                continue;
            }
            parts(outline(usize::from(g))?, &mut wanted)?;
        }

        let (mut new_glyf, mut new_loca) = (Vec::new(), Vec::with_capacity((count + 1) * 4));
        for (i, &kept) in keep.iter().enumerate() {
            new_loca.extend_from_slice(&(new_glyf.len() as u32).to_be_bytes());
            if kept {
                new_glyf.extend_from_slice(outline(i)?);
                new_glyf.resize(new_glyf.len().next_multiple_of(4), 0);
            }
        }
        new_loca.extend_from_slice(&(new_glyf.len() as u32).to_be_bytes());
        let mut new_head = head.to_vec();
        new_head.get_mut(8..12)?.fill(0); // the checksum of the whole file, which readers do not check
        new_head.get_mut(50..52)?.copy_from_slice(&1u16.to_be_bytes()); // long offsets

        // in the order of their tags, as the table directory wants them
        let tables: [(&[u8; 4], &[u8]); 6] = [
            (b"glyf", &new_glyf),
            (b"head", &new_head),
            (b"hhea", self.table(b"hhea")?),
            (b"hmtx", self.table(b"hmtx")?),
            (b"loca", &new_loca),
            (b"maxp", self.table(b"maxp")?),
        ];
        // version 1.0, 6 tables, searchRange 64, entrySelector 2, rangeShift 32
        let mut out = alloc::vec![0, 1, 0, 0, 0, 6, 0, 64, 0, 2, 0, 32];
        let mut from = out.len() + tables.len() * 16;
        for (tag, data) in tables {
            let sum = data.chunks(4).fold(0u32, |sum, c| {
                let mut word = [0; 4];
                word[..c.len()].copy_from_slice(c);
                sum.wrapping_add(u32::from_be_bytes(word))
            });
            out.extend_from_slice(tag);
            out.extend_from_slice(&sum.to_be_bytes());
            out.extend_from_slice(&(from as u32).to_be_bytes());
            out.extend_from_slice(&(data.len() as u32).to_be_bytes());
            from += data.len().next_multiple_of(4);
        }
        for (_, data) in tables {
            out.extend_from_slice(data);
            out.resize(out.len().next_multiple_of(4), 0);
        }
        Some(out)
    }
}

/// Add the glyphs a composite outline is made of.
fn parts(outline: &[u8], to: &mut Vec<u16>) -> Option<()> {
    if u16_at(outline, 0).is_none_or(|contours| (contours as i16) >= 0) {
        return Some(());
    }
    let mut at = 10;
    loop {
        let flags = u16_at(outline, at)?;
        to.push(u16_at(outline, at + 2)?);
        // the arguments (words or bytes), then a scale, two scales or a matrix
        at += 4 + if flags & 1 != 0 { 4 } else { 2 };
        at += match () {
            _ if flags & 8 != 0 => 2,
            _ if flags & 64 != 0 => 4,
            _ if flags & 128 != 0 => 8,
            _ => 0,
        };
        if flags & 32 == 0 {
            return Some(());
        }
    }
}
