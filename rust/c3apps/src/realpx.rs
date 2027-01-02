//! Pictures of an app's own in the real pixels of its window, so that they are sharp at every interface size
//! (docs/graphics/ui-scale.md). An app lays out in logical pixels; what it computes itself (a photo, a page) it computes
//! for the real area and draws here.

use meokit::gfx::{Color, Surface};
use meokit::ui::Rect;

/// `v` logical pixels in real ones, rounded as the drawing library rounds.
pub fn px(v: i32, percent: i32) -> i32 {
    (v * percent + 50).div_euclid(100)
}

/// The real pixels that `r` covers: its edges are rounded, not its size, as `fill` does it.
pub fn area(r: Rect, percent: i32) -> Rect {
    let (x, y) = (px(r.x, percent), px(r.y, percent));
    Rect { x, y, w: px(r.x + r.w, percent) - x, h: px(r.y + r.h, percent) - y }
}

/// Draw the logical `r` of `canvas` in real pixels. `draw` gets a surface where a pixel is a real one and the
/// place of the top left corner of `r` on it. At 100 % that is `canvas` itself; at another size it is a surface
/// filled with `ground`, copied one for one. `version` must change with what is drawn.
pub fn paint(canvas: &mut Surface, r: Rect, ground: Color, version: u32, draw: impl FnOnce(&mut Surface, (i32, i32))) {
    let percent = canvas.percent();
    if percent == 100 {
        return draw(canvas, (r.x, r.y));
    }
    let real = area(r, percent);
    canvas.sample(r.x, r.y, real.w, real.h, 100, version, |s| {
        s.fill(0, 0, real.w, real.h, ground);
        draw(s, (0, 0));
    });
}
