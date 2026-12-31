//! Quarter turns and mirror images, and the EXIF orientation that is made of them.

use crate::frame::Image;
use crate::picture::{alloc_pixels, Error};

/// The eight ways to lay a picture down. The numbers are those of the EXIF "Orientation" tag: what has to be
/// done to the stored picture to see it upright.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub enum Orientation {
    #[default]
    Upright = 1,
    /// Left and right change places.
    FlipH = 2,
    Rotate180 = 3,
    /// Top and bottom change places.
    FlipV = 4,
    /// Rows become columns.
    Transpose = 5,
    /// A quarter turn clockwise.
    RotateRight = 6,
    /// Mirrored along the other diagonal.
    Transverse = 7,
    /// A quarter turn counterclockwise.
    RotateLeft = 8,
}

impl Orientation {
    /// From the EXIF value. Anything outside 1 to 8 means nothing and leaves the picture as it is.
    pub fn from_exif(v: u16) -> Orientation {
        use Orientation::*;
        [Upright, FlipH, Rotate180, FlipV, Transpose, RotateRight, Transverse, RotateLeft]
            .into_iter()
            .find(|o| *o as u16 == v)
            .unwrap_or_default()
    }

    /// Width and height change places.
    pub fn swaps_sides(self) -> bool {
        self as u16 >= 5
    }

    /// The size of a `w` by `h` picture afterwards.
    pub fn size(self, w: usize, h: usize) -> (usize, usize) {
        if self.swaps_sides() {
            (h, w)
        } else {
            (w, h)
        }
    }
}

/// Turn or mirror `src`. `TooLarge` when there is no memory for the result.
pub fn apply(src: &Image, o: Orientation) -> Result<Image, Error> {
    use Orientation::*;
    let (w, h) = (src.width, src.height);
    let (dw, dh) = o.size(w, h);
    let mut px = alloc_pixels(dw * dh, 0)?;
    for (y, row) in src.px.chunks_exact(w).enumerate() {
        // Where the row's first pixel goes, and the step from one pixel to the next.
        let (start, step) = match o {
            Upright => (y * w, 1isize),
            FlipH => (y * w + w - 1, -1),
            Rotate180 => ((h - 1 - y) * w + w - 1, -1),
            FlipV => ((h - 1 - y) * w, 1),
            Transpose => (y, dw as isize),
            RotateRight => (h - 1 - y, dw as isize),
            Transverse => ((dh - 1) * dw + h - 1 - y, -(dw as isize)),
            RotateLeft => ((dh - 1) * dw + y, -(dw as isize)),
        };
        let mut at = start as isize;
        for p in row {
            px[at as usize] = *p;
            at += step;
        }
    }
    Ok(Image { px, width: dw, height: dh })
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;
    use Orientation::*;

    /// 1 2 3
    /// 4 5 6
    fn six() -> Image {
        Image::from_vec(vec![1, 2, 3, 4, 5, 6], 3, 2).unwrap()
    }

    #[test]
    fn every_orientation() {
        let cases: [(Orientation, usize, [u32; 6]); 8] = [
            (Upright, 3, [1, 2, 3, 4, 5, 6]),
            (FlipH, 3, [3, 2, 1, 6, 5, 4]),
            (Rotate180, 3, [6, 5, 4, 3, 2, 1]),
            (FlipV, 3, [4, 5, 6, 1, 2, 3]),
            (Transpose, 2, [1, 4, 2, 5, 3, 6]),
            (RotateRight, 2, [4, 1, 5, 2, 6, 3]),
            (Transverse, 2, [6, 3, 5, 2, 4, 1]),
            (RotateLeft, 2, [3, 6, 2, 5, 1, 4]),
        ];
        for (i, (o, w, want)) in cases.into_iter().enumerate() {
            let r = apply(&six(), o).unwrap();
            assert_eq!((r.width(), r.pixels()), (w, &want[..]), "{o:?}");
            assert_eq!(Orientation::from_exif(i as u16 + 1), o);
        }
        assert_eq!(Orientation::from_exif(0), Upright);
        assert_eq!(Orientation::from_exif(9), Upright);
    }

    #[test]
    fn turns_undo_each_other() {
        let r = apply(&apply(&six(), RotateRight).unwrap(), RotateLeft).unwrap();
        assert_eq!(r, six());
    }
}
