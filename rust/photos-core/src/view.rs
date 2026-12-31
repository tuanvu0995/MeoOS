//! Zoom and pan: which part of a picture is shown where.
//!
//! The scale is screen pixels per picture pixel in 1/65536 (`ONE` is 100%). The picture is first scaled,
//! then a window of it is shown, which is what `c3pixel::resample` computes.

use c3pixel::Rect;

/// A scale of 100%.
pub const ONE: u32 = 1 << 16;
/// The steps of "zoom in" and "zoom out", in percent.
pub const STEPS: [u32; 17] = [2, 5, 10, 15, 25, 33, 50, 67, 100, 150, 200, 300, 400, 600, 800, 1200, 1600];

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Zoom {
    /// The whole picture in the window. A small picture is not enlarged.
    Fit,
    /// A scale in 1/65536.
    At(u32),
}

/// What to compute and where to put it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Placement {
    /// The size the whole picture has at this scale.
    pub scaled: (u32, u32),
    /// The part of the scaled picture that is visible.
    pub window: Rect,
    /// Where that part goes in the window.
    pub at: (i32, i32),
}

#[derive(Clone, Copy, Debug)]
pub struct View {
    picture: (u32, u32),
    screen: (u32, u32),
    zoom: Zoom,
    /// Top left corner of the scaled picture on the screen; only used along the axes where it overflows.
    offset: (i64, i64),
}

impl View {
    /// `picture` and `screen` (the area that shows it) are sizes in pixels, each at least 1.
    pub fn new(picture: (u32, u32), screen: (u32, u32)) -> View {
        let at_least = |s: (u32, u32)| (s.0.clamp(1, 1 << 16), s.1.clamp(1, 1 << 16));
        View { picture: at_least(picture), screen: at_least(screen), zoom: Zoom::Fit, offset: (0, 0) }
    }

    pub fn zoom(&self) -> Zoom {
        self.zoom
    }

    pub fn scale(&self) -> u32 {
        match self.zoom {
            Zoom::At(s) => s,
            Zoom::Fit => {
                let of = |screen: u32, picture: u32| (u64::from(screen) << 16) / u64::from(picture);
                let s = of(self.screen.0, self.picture.0).min(of(self.screen.1, self.picture.1));
                s.clamp(1, u64::from(ONE)) as u32
            }
        }
    }

    /// The scale as a whole number of percent, rounded.
    pub fn percent(&self) -> u32 {
        ((u64::from(self.scale()) * 100 + u64::from(ONE / 2)) >> 16) as u32
    }

    fn scaled(&self) -> (u32, u32) {
        let s = u64::from(self.scale());
        let side = |v: u32| ((u64::from(v) * s + u64::from(ONE / 2)) >> 16).clamp(1, 1 << 20) as u32;
        (side(self.picture.0), side(self.picture.1))
    }

    /// Where the scaled picture's top left corner is on the screen.
    fn origin(&self) -> (i64, i64) {
        let scaled = self.scaled();
        let axis = |scaled: u32, screen: u32, offset: i64| {
            let (scaled, screen) = (i64::from(scaled), i64::from(screen));
            if scaled <= screen {
                (screen - scaled) / 2
            } else {
                offset.clamp(screen - scaled, 0)
            }
        };
        (axis(scaled.0, self.screen.0, self.offset.0), axis(scaled.1, self.screen.1, self.offset.1))
    }

    pub fn placement(&self) -> Placement {
        let (scaled, o) = (self.scaled(), self.origin());
        let axis = |o: i64, scaled: u32, screen: u32| {
            let from = (-o).max(0);
            let len = (i64::from(scaled) - from).min(i64::from(screen) - o.max(0));
            (from as i32, len as i32, o.max(0) as i32)
        };
        let (x, w, sx) = axis(o.0, scaled.0, self.screen.0);
        let (y, h, sy) = axis(o.1, scaled.1, self.screen.1);
        Placement { scaled, window: Rect::new(x, y, w, h), at: (sx, sy) }
    }

    /// True when there is something to drag.
    pub fn can_pan(&self) -> bool {
        let s = self.scaled();
        s.0 > self.screen.0 || s.1 > self.screen.1
    }

    /// Move the picture with the pointer.
    pub fn pan(&mut self, dx: i32, dy: i32) {
        let o = self.origin();
        self.offset = (o.0 + i64::from(dx), o.1 + i64::from(dy));
        self.offset = self.origin();
    }

    /// Change the zoom so that the picture point under `anchor` (a screen position) stays there.
    pub fn set_zoom(&mut self, zoom: Zoom, anchor: (i32, i32)) {
        let (o, old) = (self.origin(), i64::from(self.scale()));
        self.zoom = match zoom {
            Zoom::At(s) => Zoom::At(s.clamp(percent(STEPS[0]), percent(STEPS[STEPS.len() - 1]))),
            z => z,
        };
        let new = i64::from(self.scale());
        let axis = |a: i32, o: i64| i64::from(a) - (i64::from(a) - o) * new / old;
        self.offset = (axis(anchor.0, o.0), axis(anchor.1, o.1));
        self.offset = self.origin();
    }

    /// The next step up, keeping `anchor` in place.
    pub fn zoom_in(&mut self, anchor: (i32, i32)) {
        let now = self.scale();
        if let Some(p) = STEPS.iter().find(|&&p| percent(p) > now + now / 100) {
            self.set_zoom(Zoom::At(percent(*p)), anchor);
        }
    }

    pub fn zoom_out(&mut self, anchor: (i32, i32)) {
        let now = self.scale();
        if let Some(p) = STEPS.iter().rev().find(|&&p| percent(p) + now / 100 < now) {
            self.set_zoom(Zoom::At(percent(*p)), anchor);
        }
    }

    pub fn centre(&self) -> (i32, i32) {
        (self.screen.0 as i32 / 2, self.screen.1 as i32 / 2)
    }

    /// The window changed its size.
    pub fn resize(&mut self, screen: (u32, u32)) {
        *self = View { zoom: self.zoom, offset: self.offset, ..View::new(self.picture, screen) };
        self.offset = self.origin();
    }

    /// The position in the picture under a screen position, in 1/16 pixel (the unit of `c3pixel::draw`).
    /// It may lie outside the picture.
    pub fn to_picture(&self, x: i32, y: i32) -> (i32, i32) {
        let (o, s) = (self.origin(), i64::from(self.scale()));
        // The middle of the screen pixel.
        let axis = |v: i32, o: i64| (((i64::from(v) - o) * 2 + 1) * 8 * i64::from(ONE) / s) as i32;
        (axis(x, o.0), axis(y, o.1))
    }

    /// The screen rectangle that shows a rectangle of the picture.
    pub fn to_screen(&self, r: Rect) -> Rect {
        let (o, s) = (self.origin(), i64::from(self.scale()));
        let axis = |v: i32, o: i64| (o + ((i64::from(v) * s + i64::from(ONE / 2)) >> 16)) as i32;
        let (x, y) = (axis(r.x, o.0), axis(r.y, o.1));
        Rect::new(x, y, axis(r.x + r.w, o.0) - x, axis(r.y + r.h, o.1) - y)
    }

    /// The reverse of `to_screen`, limited to the picture and at least 1 x 1.
    pub fn rect_to_picture(&self, r: Rect) -> Rect {
        let (o, s) = (self.origin(), i64::from(self.scale()));
        let axis = |v: i32, o: i64, max: u32| {
            (((i64::from(v) - o) * i64::from(ONE) + s / 2).div_euclid(s)).clamp(0, i64::from(max)) as i32
        };
        let (x, y) = (axis(r.x, o.0, self.picture.0 - 1), axis(r.y, o.1, self.picture.1 - 1));
        let (x1, y1) = (axis(r.x + r.w, o.0, self.picture.0), axis(r.y + r.h, o.1, self.picture.1));
        Rect::new(x, y, (x1 - x).max(1), (y1 - y).max(1))
    }
}

/// A scale in 1/65536 from percent.
pub const fn percent(p: u32) -> u32 {
    ((p as u64 * ONE as u64 + 50) / 100) as u32
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn fit_shows_everything_and_does_not_enlarge() {
        let v = View::new((1200, 800), (900, 500));
        assert_eq!(v.percent(), 63);
        let p = v.placement();
        assert_eq!((p.scaled, p.window, p.at), ((750, 500), Rect::new(0, 0, 750, 500), (75, 0)));
        assert!(!v.can_pan());
        let small = View::new((10, 20), (900, 500)).placement();
        assert_eq!((small.scaled, small.at), ((10, 20), (445, 240)));
    }

    #[test]
    fn zoom_keeps_the_point_under_the_pointer() {
        let mut v = View::new((4000, 3000), (800, 600));
        let anchor = (600, 150);
        let before = v.to_picture(anchor.0, anchor.1);
        v.set_zoom(Zoom::At(ONE), anchor);
        let after = v.to_picture(anchor.0, anchor.1);
        assert!((before.0 - after.0).abs() <= 80 && (before.1 - after.1).abs() <= 80, "{before:?} {after:?}");
        assert_eq!(v.percent(), 100);
        assert_eq!(v.placement().window.w, 800);
    }

    #[test]
    fn steps_go_up_and_down_and_stop() {
        let mut v = View::new((1200, 800), (900, 500));
        v.zoom_in(v.centre());
        assert_eq!(v.percent(), 67);
        v.zoom_out(v.centre());
        assert_eq!(v.percent(), 50);
        for _ in 0..40 {
            v.zoom_in(v.centre());
        }
        assert_eq!(v.percent(), 1600);
        for _ in 0..40 {
            v.zoom_out((0, 0));
        }
        assert_eq!(v.percent(), 2);
    }

    #[test]
    fn panning_stops_at_the_edges() {
        let mut v = View::new((2000, 1000), (500, 500));
        v.set_zoom(Zoom::At(ONE), v.centre());
        v.pan(10_000, 10_000);
        assert_eq!(v.placement().window, Rect::new(0, 0, 500, 500));
        v.pan(-100_000, -100_000);
        assert_eq!(v.placement().window, Rect::new(1500, 500, 500, 500));
        v.pan(7, 0);
        assert_eq!(v.placement().window.x, 1493);
        v.resize((3000, 3000));
        assert!(!v.can_pan());
    }

    #[test]
    fn rectangles_go_there_and_back() {
        let mut v = View::new((1200, 800), (900, 500));
        let r = Rect::new(100, 50, 640, 360);
        for zoom in [Zoom::Fit, Zoom::At(ONE * 2), Zoom::At(ONE)] {
            v.set_zoom(zoom, v.centre());
            let back = v.rect_to_picture(v.to_screen(r));
            assert!((back.x - r.x).abs() <= 1 && (back.w - r.w).abs() <= 2, "{back:?}");
        }
        assert_eq!(v.rect_to_picture(Rect::new(-9000, -9000, 99_000, 99_000)), Rect::new(0, 0, 1200, 800));
    }
}
