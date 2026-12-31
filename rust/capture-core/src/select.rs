//! Area selection geometry and window picking. Everything is a pure function of the starting rectangle and
//! the pointer or key, so the overlay window only has to draw the result.
//!
//! Coordinates are screen pixels. `bounds` is the rectangle a selection must stay inside (the screen). A
//! selection is never empty: the smallest is 1 x 1.

use alloc::format;
use alloc::string::String;
use c3pixel::Rect;

/// The eight places a selection can be resized from.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Handle {
    NW,
    N,
    NE,
    E,
    SE,
    S,
    SW,
    W,
}

pub const HANDLES: [Handle; 8] =
    [Handle::NW, Handle::N, Handle::NE, Handle::E, Handle::SE, Handle::S, Handle::SW, Handle::W];

/// How near the pointer must be to a handle's centre, in pixels on each axis, to take hold of it.
pub const GRAB: i32 = 6;
/// Arrow keys move the selection by 1 pixel, with Shift by this many.
pub const BIG_STEP: i32 = 10;

impl Handle {
    /// Which edges the handle moves: (left, top, right, bottom).
    const fn edges(self) -> (bool, bool, bool, bool) {
        match self {
            Handle::NW => (true, true, false, false),
            Handle::N => (false, true, false, false),
            Handle::NE => (false, true, true, false),
            Handle::E => (false, false, true, false),
            Handle::SE => (false, false, true, true),
            Handle::S => (false, false, false, true),
            Handle::SW => (true, false, false, true),
            Handle::W => (true, false, false, false),
        }
    }

    /// The centre of the handle on the outline of `r`: corners and the middle of each side.
    pub fn point(self, r: Rect) -> (i32, i32) {
        let (left, top, right, bottom) = self.edges();
        let x = if left {
            r.x
        } else if right {
            r.x + r.w - 1
        } else {
            r.x + (r.w - 1) / 2
        };
        let y = if top {
            r.y
        } else if bottom {
            r.y + r.h - 1
        } else {
            r.y + (r.h - 1) / 2
        };
        (x, y)
    }
}

/// What the pointer is over.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Hit {
    Outside,
    Inside,
    Handle(Handle),
}

/// What is at (`x`, `y`) for selection `sel`. Handles win over the inside; where two handles of a small
/// selection overlap, the nearest one wins and corners win a tie.
pub fn hit_test(sel: Rect, x: i32, y: i32) -> Hit {
    hit_near(sel, x, y, GRAB)
}

/// `hit_test` with another reach than `GRAB`: a handle is drawn larger at a larger interface size.
pub fn hit_near(sel: Rect, x: i32, y: i32, grab: i32) -> Hit {
    let mut best: Option<(i32, Handle)> = None;
    for h in HANDLES {
        let (hx, hy) = h.point(sel);
        let (dx, dy) = ((x - hx).abs(), (y - hy).abs());
        if dx <= grab && dy <= grab {
            let corner = matches!(h, Handle::NW | Handle::NE | Handle::SE | Handle::SW);
            let score = 2 * (dx + dy) + i32::from(!corner);
            if best.is_none_or(|(s, _)| score < s) {
                best = Some((score, h));
            }
        }
    }
    match best {
        Some((_, h)) => Hit::Handle(h),
        None if sel.contains(x, y) => Hit::Inside,
        None => Hit::Outside,
    }
}

fn clamp_point(x: i32, y: i32, bounds: Rect) -> (i32, i32) {
    (x.clamp(bounds.x, bounds.x + bounds.w - 1), y.clamp(bounds.y, bounds.y + bounds.h - 1))
}

/// Build a rectangle of at least 1 x 1 from two edges per axis given in any order (right and bottom are
/// exclusive), inside `bounds`.
fn from_edges(x0: i32, y0: i32, x1: i32, y1: i32, bounds: Rect) -> Rect {
    let fix = |a: i32, b: i32, lo: i32, hi: i32| {
        let (a, b) = (a.min(b).clamp(lo, hi), a.max(b).clamp(lo, hi));
        if b > a {
            (a, b)
        } else if a < hi {
            (a, a + 1)
        } else {
            (hi - 1, hi)
        }
    };
    let (left, right) = fix(x0, x1, bounds.x, bounds.x + bounds.w);
    let (top, bottom) = fix(y0, y1, bounds.y, bounds.y + bounds.h);
    Rect::new(left, top, right - left, bottom - top)
}

/// The selection spanned by dragging from `anchor` to `pointer`: as wide and high as the pointer travelled, so
/// that 200 to 520 is 320. A drag that reaches the last column or row takes it in. A pointer outside `bounds`
/// counts as on its edge.
pub fn span(anchor: (i32, i32), pointer: (i32, i32), bounds: Rect) -> Rect {
    let (ax, ay) = clamp_point(anchor.0, anchor.1, bounds);
    let (px, py) = clamp_point(pointer.0, pointer.1, bounds);
    // the far edge is exclusive; the pointer cannot go past the last pixel, so there it counts as beyond
    let far = |p: i32, end: i32| if p == end - 1 { end } else { p };
    let (x1, y1) = (far(ax.max(px), bounds.x + bounds.w), far(ay.max(py), bounds.y + bounds.h));
    from_edges(ax.min(px), ay.min(py), x1, y1, bounds)
}

/// `start` with the edges of `handle` moved by (`dx`, `dy`). Dragging an edge past the opposite one flips
/// the selection instead of stopping.
pub fn resize(start: Rect, handle: Handle, dx: i32, dy: i32, bounds: Rect) -> Rect {
    let (left, top, right, bottom) = handle.edges();
    let x0 = start.x + if left { dx } else { 0 };
    let y0 = start.y + if top { dy } else { 0 };
    let x1 = start.x + start.w + if right { dx } else { 0 };
    let y1 = start.y + start.h + if bottom { dy } else { 0 };
    from_edges(x0, y0, x1, y1, bounds)
}

/// `r` moved by (`dx`, `dy`) with its size kept; it stops at the edges of `bounds`. Also the arrow keys:
/// a step of 1, or `BIG_STEP` with Shift.
pub fn move_by(r: Rect, dx: i32, dy: i32, bounds: Rect) -> Rect {
    let r = fit(r, bounds);
    let x = r.x.saturating_add(dx).clamp(bounds.x, bounds.x + bounds.w - r.w);
    let y = r.y.saturating_add(dy).clamp(bounds.y, bounds.y + bounds.h - r.h);
    Rect::new(x, y, r.w, r.h)
}

/// `r` made to lie inside `bounds`: shrunk when larger, then shifted. For a remembered selection after the
/// screen size changed.
pub fn fit(r: Rect, bounds: Rect) -> Rect {
    let w = r.w.clamp(1, bounds.w);
    let h = r.h.clamp(1, bounds.h);
    Rect::new(r.x.clamp(bounds.x, bounds.x + bounds.w - w), r.y.clamp(bounds.y, bounds.y + bounds.h - h), w, h)
}

/// One pointer drag on the selection overlay, from button down to button up.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Drag {
    /// Draw a new selection from the point where the button went down.
    New { anchor: (i32, i32) },
    /// Move the selection that was there.
    Move { start: Rect, from: (i32, i32) },
    /// Resize it from a handle.
    Resize { start: Rect, handle: Handle, from: (i32, i32) },
}

impl Drag {
    /// The drag that starts when the button goes down at (`x`, `y`) with `sel` on screen.
    pub fn begin(sel: Option<Rect>, x: i32, y: i32) -> Drag {
        Drag::begin_near(sel, x, y, GRAB)
    }

    /// `begin` with the reach `grab` around a handle.
    pub fn begin_near(sel: Option<Rect>, x: i32, y: i32, grab: i32) -> Drag {
        match sel.map(|s| (s, hit_near(s, x, y, grab))) {
            Some((start, Hit::Handle(handle))) => Drag::Resize { start, handle, from: (x, y) },
            Some((start, Hit::Inside)) => Drag::Move { start, from: (x, y) },
            _ => Drag::New { anchor: (x, y) },
        }
    }

    /// The selection while the pointer is at (`x`, `y`).
    pub fn at(&self, x: i32, y: i32, bounds: Rect) -> Rect {
        match *self {
            Drag::New { anchor } => span(anchor, (x, y), bounds),
            Drag::Move { start, from } => move_by(start, x - from.0, y - from.1, bounds),
            Drag::Resize { start, handle, from } => resize(start, handle, x - from.0, y - from.1, bounds),
        }
    }
}

/// The size label shown beside the selection: "640 x 360".
pub fn size_label(r: Rect) -> String {
    format!("{} x {}", r.w, r.h)
}

/// A selection as text for the settings store ("x,y,w,h"), so the last area can be offered again.
pub fn to_text(r: Rect) -> String {
    format!("{},{},{},{}", r.x, r.y, r.w, r.h)
}

/// The reverse of `to_text`. None for anything else, including an empty or negative size.
pub fn from_text(text: &str) -> Option<Rect> {
    let mut it = text.split(',').map(|p| p.trim().parse::<i32>().ok());
    let r = Rect::new(it.next()??, it.next()??, it.next()??, it.next()??);
    if it.next().is_some() || r.is_empty() {
        return None;
    }
    Some(r)
}

/// A window that can be captured, as the display server lists them.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Target {
    pub id: i32,
    /// The whole window on screen, frame and title bar included.
    pub frame: Rect,
    /// Stacking order: the larger, the nearer to the user.
    pub z: i32,
}

/// The topmost window under (`x`, `y`): the one the outline is drawn around in Window mode.
pub fn pick_window(targets: &[Target], x: i32, y: i32) -> Option<Target> {
    targets.iter().filter(|t| t.frame.contains(x, y)).max_by_key(|t| t.z).copied()
}

#[cfg(test)]
mod tests {
    use super::*;

    const SCREEN: Rect = Rect::new(0, 0, 1280, 800);
    const SEL: Rect = Rect::new(100, 200, 640, 360);

    fn inside(r: Rect, b: Rect) -> bool {
        r.w >= 1 && r.h >= 1 && r.x >= b.x && r.y >= b.y && r.x + r.w <= b.x + b.w && r.y + r.h <= b.y + b.h
    }

    #[test]
    fn handle_points_sit_on_the_outline() {
        assert_eq!(Handle::NW.point(SEL), (100, 200));
        assert_eq!(Handle::N.point(SEL), (419, 200));
        assert_eq!(Handle::NE.point(SEL), (739, 200));
        assert_eq!(Handle::E.point(SEL), (739, 379));
        assert_eq!(Handle::SE.point(SEL), (739, 559));
        assert_eq!(Handle::S.point(SEL), (419, 559));
        assert_eq!(Handle::SW.point(SEL), (100, 559));
        assert_eq!(Handle::W.point(SEL), (100, 379));
        for h in HANDLES {
            assert_eq!(h.point(Rect::new(7, 9, 1, 1)), (7, 9));
        }
    }

    #[test]
    fn hit_test_finds_handles_inside_and_outside() {
        for h in HANDLES {
            let (x, y) = h.point(SEL);
            assert_eq!(hit_test(SEL, x, y), Hit::Handle(h));
            assert_eq!(hit_test(SEL, x + GRAB, y - GRAB), Hit::Handle(h));
        }
        assert_eq!(hit_test(SEL, 100 - GRAB - 1, 200), Hit::Outside);
        assert_eq!(hit_test(SEL, 300, 300), Hit::Inside);
        assert_eq!(hit_test(SEL, 100, 300), Hit::Inside, "on the outline between two handles");
        assert_eq!(hit_test(SEL, 50, 50), Hit::Outside);
        assert_eq!(hit_test(SEL, 740, 300), Hit::Outside);
    }

    #[test]
    fn a_handle_can_have_a_wider_reach() {
        assert_eq!(hit_near(SEL, 100 - 9, 200, 9), Hit::Handle(Handle::NW));
        assert_eq!(hit_near(SEL, 100 - 10, 200, 9), Hit::Outside);
        assert_eq!(
            Drag::begin_near(Some(SEL), 91, 191, 9),
            Drag::Resize { start: SEL, handle: Handle::NW, from: (91, 191) }
        );
    }

    #[test]
    fn on_a_tiny_selection_the_nearest_handle_wins() {
        let tiny = Rect::new(500, 500, 9, 9);
        assert_eq!(hit_test(tiny, 500, 500), Hit::Handle(Handle::NW));
        assert_eq!(hit_test(tiny, 508, 508), Hit::Handle(Handle::SE));
        assert_eq!(hit_test(tiny, 504, 500), Hit::Handle(Handle::N));
        assert_eq!(hit_test(tiny, 495, 495), Hit::Handle(Handle::NW));
        let dot = Rect::new(500, 500, 1, 1);
        assert_eq!(hit_test(dot, 500, 500), Hit::Handle(Handle::NW), "all eight coincide: a corner wins");
    }

    #[test]
    fn span_is_as_large_as_the_drag_in_any_direction() {
        assert_eq!(span((100, 200), (740, 560), SCREEN), SEL);
        assert_eq!(span((740, 560), (100, 200), SCREEN), SEL);
        assert_eq!(span((740, 200), (100, 560), SCREEN), SEL);
        assert_eq!(span((5, 5), (5, 5), SCREEN), Rect::new(5, 5, 1, 1));
    }

    #[test]
    fn span_stops_at_the_screen() {
        assert_eq!(span((1000, 700), (5000, 5000), SCREEN), Rect::new(1000, 700, 280, 100));
        assert_eq!(span((10, 10), (-50, -50), SCREEN), Rect::new(0, 0, 10, 10));
        assert_eq!(span((-9, -9), (-50, 900), SCREEN), Rect::new(0, 0, 1, 800));
        let off = Rect::new(1280, 0, 800, 600); // a second screen to the right
        assert_eq!(span((1300, 10), (0, 20), off), Rect::new(1280, 10, 20, 10));
    }

    #[test]
    fn resize_moves_only_the_edges_of_the_handle() {
        assert_eq!(resize(SEL, Handle::E, 10, 99, SCREEN), Rect::new(100, 200, 650, 360));
        assert_eq!(resize(SEL, Handle::W, 10, 99, SCREEN), Rect::new(110, 200, 630, 360));
        assert_eq!(resize(SEL, Handle::N, 99, -20, SCREEN), Rect::new(100, 180, 640, 380));
        assert_eq!(resize(SEL, Handle::S, 99, -20, SCREEN), Rect::new(100, 200, 640, 340));
        assert_eq!(resize(SEL, Handle::NW, 5, 6, SCREEN), Rect::new(105, 206, 635, 354));
        assert_eq!(resize(SEL, Handle::NE, 5, 6, SCREEN), Rect::new(100, 206, 645, 354));
        assert_eq!(resize(SEL, Handle::SE, 5, 6, SCREEN), Rect::new(100, 200, 645, 366));
        assert_eq!(resize(SEL, Handle::SW, 5, 6, SCREEN), Rect::new(105, 200, 635, 366));
    }

    #[test]
    fn resize_flips_past_the_opposite_edge_and_never_empties() {
        // The right edge dragged 700 px left ends 60 px left of the old left edge.
        assert_eq!(resize(SEL, Handle::E, -700, 0, SCREEN), Rect::new(40, 200, 60, 360));
        assert_eq!(resize(SEL, Handle::N, 0, 400, SCREEN), Rect::new(100, 560, 640, 40));
        assert_eq!(resize(SEL, Handle::E, -640, 0, SCREEN), Rect::new(100, 200, 1, 360));
        assert_eq!(resize(SEL, Handle::SE, -640, -360, SCREEN), Rect::new(100, 200, 1, 1));
        let at_edge = Rect::new(1270, 790, 10, 10);
        assert_eq!(resize(at_edge, Handle::NW, 10, 10, SCREEN), Rect::new(1279, 799, 1, 1));
    }

    #[test]
    fn resize_stops_at_the_screen() {
        assert_eq!(resize(SEL, Handle::SE, 9999, 9999, SCREEN), Rect::new(100, 200, 1180, 600));
        assert_eq!(resize(SEL, Handle::NW, -9999, -9999, SCREEN), Rect::new(0, 0, 740, 560));
        assert_eq!(resize(SEL, Handle::E, i32::MIN / 2, 0, SCREEN), Rect::new(0, 200, 100, 360));
    }

    #[test]
    fn move_keeps_the_size_and_stops_at_the_edges() {
        assert_eq!(move_by(SEL, 10, -20, SCREEN), Rect::new(110, 180, 640, 360));
        assert_eq!(move_by(SEL, -5000, 5000, SCREEN), Rect::new(0, 440, 640, 360));
        assert_eq!(move_by(SEL, i32::MAX, i32::MIN, SCREEN), Rect::new(640, 0, 640, 360));
        assert_eq!(move_by(SCREEN, 5, 5, SCREEN), SCREEN);
    }

    #[test]
    fn arrow_keys_nudge() {
        assert_eq!(move_by(SEL, 1, 0, SCREEN).x, 101);
        assert_eq!(move_by(SEL, 0, -BIG_STEP, SCREEN).y, 190);
        let at_left = Rect::new(3, 200, 50, 50);
        assert_eq!(move_by(at_left, -BIG_STEP, 0, SCREEN).x, 0, "a big step ends at the edge");
    }

    #[test]
    fn fit_brings_a_remembered_area_back_on_screen() {
        let small = Rect::new(0, 0, 800, 600);
        assert_eq!(fit(SEL, SCREEN), SEL);
        assert_eq!(fit(Rect::new(700, 500, 640, 360), small), Rect::new(160, 240, 640, 360));
        assert_eq!(fit(Rect::new(-50, 900, 2000, 2000), small), small);
        assert_eq!(fit(Rect::new(10, 10, 0, -4), small), Rect::new(10, 10, 1, 1));
    }

    #[test]
    fn a_drag_starts_from_what_is_under_the_pointer() {
        assert_eq!(Drag::begin(None, 300, 300), Drag::New { anchor: (300, 300) });
        assert_eq!(Drag::begin(Some(SEL), 20, 20), Drag::New { anchor: (20, 20) });
        assert_eq!(Drag::begin(Some(SEL), 300, 300), Drag::Move { start: SEL, from: (300, 300) });
        assert_eq!(
            Drag::begin(Some(SEL), 741, 561),
            Drag::Resize { start: SEL, handle: Handle::SE, from: (741, 561) }
        );
    }

    #[test]
    fn a_drag_follows_the_pointer() {
        let new = Drag::begin(None, 100, 200);
        assert_eq!(new.at(740, 560, SCREEN), SEL);
        let mv = Drag::begin(Some(SEL), 300, 300);
        assert_eq!(mv.at(310, 290, SCREEN), Rect::new(110, 190, 640, 360));
        assert_eq!(mv.at(300, 300, SCREEN), SEL, "back at the start gives the start");
        let rs = Drag::begin(Some(SEL), 741, 561);
        assert_eq!(rs.at(751, 571, SCREEN), Rect::new(100, 200, 650, 370));
    }

    #[test]
    fn every_result_stays_inside_the_screen() {
        // A sweep over pointer positions far outside and inside, for every kind of drag.
        let mut drags = vec![Drag::New { anchor: (640, 400) }, Drag::Move { start: SEL, from: (300, 300) }];
        drags.extend(HANDLES.map(|handle| Drag::Resize { start: SEL, handle, from: handle.point(SEL) }));
        for d in drags {
            for x in (-3000..3000).step_by(137) {
                for y in (-3000..3000).step_by(191) {
                    let r = d.at(x, y, SCREEN);
                    assert!(inside(r, SCREEN), "{d:?} at {x},{y} gave {r:?}");
                }
            }
        }
    }

    #[test]
    fn labels_and_saved_text() {
        assert_eq!(size_label(SEL), "640 x 360");
        assert_eq!(to_text(SEL), "100,200,640,360");
        assert_eq!(from_text("100,200,640,360"), Some(SEL));
        assert_eq!(from_text(" 1, 2 ,3,4 "), Some(Rect::new(1, 2, 3, 4)));
        for bad in ["", "1,2,3", "1,2,3,4,5", "1,2,0,4", "1,2,3,-4", "a,b,c,d", "1,2,3,99999999999"] {
            assert_eq!(from_text(bad), None, "{bad:?}");
        }
    }

    #[test]
    fn the_topmost_window_under_the_pointer_is_picked() {
        let targets = [
            Target { id: 1, frame: Rect::new(0, 0, 500, 400), z: 1 },
            Target { id: 2, frame: Rect::new(200, 100, 500, 400), z: 3 },
            Target { id: 3, frame: Rect::new(250, 150, 100, 100), z: 2 },
        ];
        assert_eq!(pick_window(&targets, 50, 50).map(|t| t.id), Some(1));
        assert_eq!(pick_window(&targets, 300, 200).map(|t| t.id), Some(2));
        assert_eq!(pick_window(&targets, 699, 499).map(|t| t.id), Some(2));
        assert_eq!(pick_window(&targets, 900, 700), None);
        assert_eq!(pick_window(&[], 0, 0), None);
    }
}
