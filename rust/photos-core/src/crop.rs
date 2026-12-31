//! The crop rectangle. Dragging, handles and arrow keys are `capture_core::select`'s; this module adds the
//! fixed shapes. Apply it to the rectangle that `select` returns, in picture pixels.

use c3pixel::Rect;
pub use capture_core::select::{Drag, Handle, Hit};

/// The entries of the "Shape" list.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Shape {
    #[default]
    Free,
    /// The picture's own proportions.
    Original,
    Square,
    FourThree,
    Wide,
}

impl Shape {
    /// Width to height, for a picture of `size`. A tall picture gets the upright form of 4:3 and 16:9.
    pub fn ratio(self, size: (u32, u32)) -> Option<(u32, u32)> {
        let turned = |w, h| Some(if size.1 > size.0 { (h, w) } else { (w, h) });
        match self {
            Shape::Free => None,
            Shape::Original => Some((size.0.max(1), size.1.max(1))),
            Shape::Square => Some((1, 1)),
            Shape::FourThree => turned(4, 3),
            Shape::Wide => turned(16, 9),
        }
    }
}

/// `r` made to the shape `ratio`, inside `bounds`. `keep` is the handle being dragged: the side or corner
/// across from it stays where it is; without one the middle stays.
pub fn shaped(r: Rect, ratio: (u32, u32), keep: Option<Handle>, bounds: Rect) -> Rect {
    let (rw, rh) = (i64::from(ratio.0.max(1)), i64::from(ratio.1.max(1)));
    let (w, h) = (i64::from(r.w.max(1)), i64::from(r.h.max(1)));
    // A side handle leads with its own direction; otherwise the larger of the two wins.
    let width_leads = match keep {
        Some(Handle::E | Handle::W) => true,
        Some(Handle::N | Handle::S) => false,
        _ => w * rh >= h * rw,
    };
    let (mut w, mut h) = if width_leads { (w, (w * rh + rw / 2) / rw) } else { ((h * rw + rh / 2) / rh, h) };
    let (bw, bh) = (i64::from(bounds.w), i64::from(bounds.h));
    if w > bw {
        (w, h) = (bw, (bw * rh + rw / 2) / rw);
    }
    if h > bh {
        (w, h) = ((bh * rw + rh / 2) / rh, bh);
    }
    let (w, h) = (w.clamp(1, bw) as i32, h.clamp(1, bh) as i32);
    use Handle::{E, N, NE, NW, S, SW, W};
    let x = match keep {
        Some(NW | W | SW) => r.x + r.w - w,
        Some(N | S) | None => r.x + (r.w - w) / 2,
        _ => r.x,
    };
    let y = match keep {
        Some(NW | N | NE) => r.y + r.h - h,
        Some(E | W) | None => r.y + (r.h - h) / 2,
        _ => r.y,
    };
    Rect::new(x.clamp(bounds.x, bounds.x + bounds.w - w), y.clamp(bounds.y, bounds.y + bounds.h - h), w, h)
}

#[cfg(test)]
mod tests {
    use super::*;

    const PICTURE: Rect = Rect::new(0, 0, 1200, 800);

    #[test]
    fn shapes() {
        assert_eq!(Shape::Wide.ratio((1200, 800)), Some((16, 9)));
        assert_eq!(Shape::Wide.ratio((800, 1200)), Some((9, 16)));
        assert_eq!(Shape::Free.ratio((1, 1)), None);
        assert_eq!(shaped(PICTURE, (1, 1), None, PICTURE), Rect::new(200, 0, 800, 800));
        assert_eq!(shaped(PICTURE, (16, 9), None, PICTURE), Rect::new(0, 62, 1200, 675));
    }

    #[test]
    fn the_far_corner_stays() {
        let r = Rect::new(100, 100, 400, 100);
        assert_eq!(shaped(r, (1, 1), Some(Handle::SE), PICTURE), Rect::new(100, 100, 400, 400));
        assert_eq!(shaped(r, (2, 1), Some(Handle::N), PICTURE), Rect::new(200, 100, 200, 100));
        assert_eq!(shaped(r, (4, 1), Some(Handle::NW), PICTURE), Rect::new(100, 100, 400, 100));
    }

    #[test]
    fn always_inside() {
        for keep in [None, Some(Handle::NW), Some(Handle::E), Some(Handle::S)] {
            for r in [Rect::new(1190, 790, 10, 10), Rect::new(0, 0, 1, 800), Rect::new(0, 0, 1200, 1)] {
                let s = shaped(r, (16, 9), keep, PICTURE);
                assert_eq!(s.clip_to(1200, 800), Some(s), "{keep:?} {r:?}");
            }
        }
    }
}
