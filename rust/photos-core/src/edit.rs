//! The changes made to one picture, with undo and redo.
//!
//! The picture as opened is kept, and every change is a small record. Undo does the remaining records again
//! from the start. Memory is two pictures, however long the list is.

use alloc::vec::Vec;
use c3pixel::adjust::{self, Adjust};
use c3pixel::draw::{self, Mask, Point};
use c3pixel::orient::{self, Orientation};
use c3pixel::picture::Error;
use c3pixel::{resample, Picture, Rect};

/// Longest list of changes; the oldest cannot be undone past this.
const HISTORY_MAX: usize = 1000;

#[derive(Clone, Debug, PartialEq)]
pub enum Shape {
    Pen(Vec<Point>),
    Line(Point, Point),
    Arrow(Point, Point),
    Rectangle(Point, Point),
    Ellipse(Point, Point),
}

/// The three entries of the line width control.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Thickness {
    Thin = 1,
    Medium = 2,
    Thick = 4,
}

impl Thickness {
    /// The width in the units of `draw`, in step with the size of the picture, so that a line looks the same
    /// on a small and a large one.
    pub fn width(self, picture: (usize, usize)) -> i32 {
        let unit = (picture.0.max(picture.1) / 300).max(2) as i32;
        self as i32 * unit * draw::SUB
    }
}

#[derive(Clone, Debug, PartialEq)]
pub enum Change {
    /// Rotate or flip.
    Turn(Orientation),
    Crop(Rect),
    Resize(u32, u32),
    Adjust(Adjust),
    /// `colour` is `0x00RRGGBB`, `width` in the units of `draw`.
    Draw {
        shape: Shape,
        width: i32,
        colour: u32,
    },
    Pixelate {
        area: Rect,
        size: u32,
    },
    /// Text that the app has rendered with the system font: its coverage over `area`.
    Stamp {
        area: Rect,
        cover: Vec<u8>,
        colour: u32,
    },
}

impl Change {
    fn apply(&self, p: &mut Picture) -> Result<(), Error> {
        match self {
            Change::Turn(o) => p.image = orient::apply(&p.image, *o)?,
            Change::Crop(r) => *p = p.crop(*r).ok_or(Error::Invalid)?,
            Change::Resize(w, h) => *p = resample::resize(p, *w, *h)?,
            Change::Adjust(a) => adjust::apply(&mut p.image, a),
            Change::Draw { shape, width, colour } => match shape {
                Shape::Pen(points) => draw::polyline(p, points, *width, *colour)?,
                Shape::Line(a, b) => draw::polyline(p, &[*a, *b], *width, *colour)?,
                Shape::Arrow(a, b) => draw::arrow(p, *a, *b, *width, *colour)?,
                Shape::Rectangle(a, b) => draw::rectangle(p, *a, *b, *width, *colour)?,
                Shape::Ellipse(a, b) => draw::ellipse(p, *a, *b, *width, *colour)?,
            },
            Change::Pixelate { area, size } => draw::pixelate(p, *area, *size)?,
            Change::Stamp { area, cover, colour } => {
                let mask = Mask::from_cover(*area, cover.clone()).ok_or(Error::Invalid)?;
                mask.paint(p, *colour);
            }
        }
        Ok(())
    }
}

pub struct Editor {
    original: Picture,
    current: Picture,
    changes: Vec<Change>,
    /// How many of `changes` are in `current`; the others can be redone.
    done: usize,
    /// The value of `done` that is in the file, if that state can still be reached.
    saved: Option<usize>,
}

impl Editor {
    pub fn new(picture: Picture) -> Editor {
        Editor { current: picture.clone(), original: picture, changes: Vec::new(), done: 0, saved: Some(0) }
    }

    /// The picture with all changes.
    pub fn picture(&self) -> &Picture {
        &self.current
    }

    pub fn can_undo(&self) -> bool {
        self.done > 0
    }

    pub fn can_redo(&self) -> bool {
        self.done < self.changes.len()
    }

    /// True when the picture differs from the file: the "*" in the title.
    pub fn dirty(&self) -> bool {
        self.saved != Some(self.done)
    }

    pub fn saved_now(&mut self) {
        self.saved = Some(self.done);
    }

    /// Make a change. When it fails, the picture stays as it was.
    pub fn apply(&mut self, change: Change) -> Result<(), Error> {
        if self.done == HISTORY_MAX {
            // The oldest change becomes part of the start.
            let first = self.changes.remove(0);
            first.apply(&mut self.original)?;
            self.done -= 1;
            self.saved = self.saved.and_then(|s| s.checked_sub(1));
        }
        // Every change but the drawing ones builds a new picture or cannot fail, so `current` is whole.
        change.apply(&mut self.current)?;
        self.forget_redo();
        self.changes.push(change);
        self.done += 1;
        Ok(())
    }

    /// Replace the last change, for a control that is still being moved (the Adjust sliders).
    pub fn amend(&mut self, change: Change) -> Result<(), Error> {
        if self.done == 0 {
            return self.apply(change);
        }
        let mut next = self.replay(self.done - 1)?;
        change.apply(&mut next)?;
        self.current = next;
        self.forget_redo();
        self.changes[self.done - 1] = change;
        if self.saved == Some(self.done) {
            self.saved = None;
        }
        Ok(())
    }

    pub fn last(&self) -> Option<&Change> {
        self.changes[..self.done].last()
    }

    pub fn undo(&mut self) -> Result<(), Error> {
        if self.done > 0 {
            self.current = self.replay(self.done - 1)?;
            self.done -= 1;
        }
        Ok(())
    }

    pub fn redo(&mut self) -> Result<(), Error> {
        if let Some(c) = self.changes.get(self.done) {
            c.apply(&mut self.current)?;
            self.done += 1;
        }
        Ok(())
    }

    /// Drop all changes ("Cancel").
    pub fn cancel(&mut self) {
        self.current = self.original.clone();
        self.changes.clear();
        self.saved = if self.saved == Some(0) { Some(0) } else { None };
        self.done = 0;
    }

    fn replay(&self, count: usize) -> Result<Picture, Error> {
        let mut p = self.original.clone();
        for c in &self.changes[..count] {
            c.apply(&mut p)?;
        }
        Ok(p)
    }

    fn forget_redo(&mut self) {
        if self.saved.is_some_and(|s| s > self.done) {
            self.saved = None;
        }
        self.changes.truncate(self.done);
    }
}

/// The other side of a size when "Keep proportions" is on: `value` is the new length of the side that is
/// `side` long now.
pub fn proportional(value: u32, side: usize, other: usize) -> u32 {
    let side = side.max(1) as u64;
    ((u64::from(value) * other as u64 + side / 2) / side).clamp(1, u64::from(u32::MAX)) as u32
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;
    use c3pixel::Image;

    fn editor() -> Editor {
        let px = (0..12).collect();
        Editor::new(Picture::opaque(Image::from_vec(px, 4, 3).unwrap()))
    }

    fn state(e: &Editor) -> (usize, usize, Vec<u32>) {
        (e.picture().width(), e.picture().height(), e.picture().image.pixels().to_vec())
    }

    #[test]
    fn undo_and_redo() {
        let mut e = editor();
        let start = state(&e);
        e.apply(Change::Turn(Orientation::RotateRight)).unwrap();
        let turned = state(&e);
        assert_eq!((turned.0, turned.1), (3, 4));
        e.apply(Change::Crop(Rect::new(1, 1, 2, 2))).unwrap();
        let cropped = state(&e);
        e.undo().unwrap();
        assert_eq!(state(&e), turned);
        e.undo().unwrap();
        e.undo().unwrap();
        assert_eq!(state(&e), start);
        assert!(!e.can_undo() && !e.dirty());
        e.redo().unwrap();
        e.redo().unwrap();
        assert_eq!(state(&e), cropped);
        assert!(!e.can_redo());
    }

    #[test]
    fn a_failed_change_leaves_no_trace() {
        let mut e = editor();
        assert!(e.apply(Change::Crop(Rect::new(9, 9, 1, 1))).is_err());
        assert!(e.apply(Change::Resize(0, 5)).is_err());
        assert!(!e.can_undo() && !e.dirty());
        assert_eq!(e.picture().width(), 4);
    }

    #[test]
    fn dirty_follows_the_saved_state() {
        let mut e = editor();
        e.apply(Change::Resize(8, 6)).unwrap();
        assert!(e.dirty());
        e.saved_now();
        assert!(!e.dirty());
        e.undo().unwrap();
        assert!(e.dirty());
        e.redo().unwrap();
        assert!(!e.dirty());
        e.undo().unwrap();
        e.apply(Change::Turn(Orientation::Rotate180)).unwrap();
        assert!(e.dirty(), "the saved state is gone, though the count is the same");
        e.cancel();
        assert!(e.dirty(), "the file has the change that was cancelled");
    }

    #[test]
    fn amend_replaces_the_last_change() {
        let mut e = editor();
        let bright = |b| Change::Adjust(Adjust { brightness: b, ..Adjust::default() });
        e.apply(bright(50)).unwrap();
        e.amend(bright(0)).unwrap();
        assert_eq!(e.picture().image.pixels()[1], 1);
        assert_eq!(e.last(), Some(&bright(0)));
        e.undo().unwrap();
        assert!(!e.can_undo());
    }

    #[test]
    fn a_long_history_forgets_the_oldest() {
        let mut e = editor();
        for _ in 0..HISTORY_MAX + 3 {
            e.apply(Change::Turn(Orientation::RotateRight)).unwrap();
        }
        let last = state(&e);
        let mut n = 0;
        while e.can_undo() {
            e.undo().unwrap();
            n += 1;
        }
        assert_eq!(n, HISTORY_MAX);
        assert!(e.dirty());
        while e.can_redo() {
            e.redo().unwrap();
        }
        assert_eq!(state(&e), last);
    }

    #[test]
    fn every_drawing_change_runs() {
        let mut e = Editor::new(Picture::opaque(Image::from_vec(vec![0; 400], 20, 20).unwrap()));
        let (a, b) = (Point::pixel(2, 2), Point::pixel(17, 15));
        let width = Thickness::Thin.width((20, 20));
        for shape in [
            Shape::Pen(vec![a, b]),
            Shape::Line(a, b),
            Shape::Arrow(a, b),
            Shape::Rectangle(a, b),
            Shape::Ellipse(a, b),
        ] {
            e.apply(Change::Draw { shape, width, colour: 0x00FF_0000 }).unwrap();
        }
        e.apply(Change::Pixelate { area: Rect::new(0, 0, 10, 10), size: 4 }).unwrap();
        e.apply(Change::Stamp { area: Rect::new(1, 1, 2, 2), cover: vec![255; 4], colour: 7 }).unwrap();
        assert_eq!(e.picture().image.pixels()[21], 7);
        assert!(e.apply(Change::Stamp { area: Rect::new(1, 1, 2, 2), cover: vec![255; 3], colour: 7 }).is_err());
    }

    #[test]
    fn proportions() {
        assert_eq!(proportional(600, 1200, 800), 400);
        assert_eq!(proportional(1, 4000, 3), 1);
    }
}
