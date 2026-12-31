//! Where a picture of the user stands on the screen. Integer arithmetic only (apps are built without floating
//! point); the pixels are scaled by `c3pixel::resample`.

/// The setting "Position".
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Position {
    /// Covers the screen; what sticks out is cut off on both sides.
    Fill,
    /// The whole picture, with background colour beside it.
    Fit,
    /// Not scaled, in the middle.
    Centre,
}

/// A picture placed on a screen: the size it is scaled to, and the part of that which shows.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Placement {
    pub scaled: (u32, u32),
    /// The top left corner of the shown part, in the scaled picture and on the screen.
    pub from: (u32, u32),
    pub at: (u32, u32),
    /// Width and height of the shown part.
    pub size: (u32, u32),
}

/// `None` when the picture or the screen has no pixels.
pub fn place(picture: (u32, u32), screen: (u32, u32), position: Position) -> Option<Placement> {
    let ((pw, ph), (w, h)) = (picture, screen);
    if pw == 0 || ph == 0 || w == 0 || h == 0 {
        return None;
    }
    // a / b >= c / d without dividing: does the width decide the size?
    let wide = u64::from(w) * u64::from(ph) >= u64::from(h) * u64::from(pw);
    let scale = |a: u32, num: u32, den: u32| {
        ((u64::from(a) * u64::from(num) + u64::from(den) / 2) / u64::from(den)).clamp(1, u64::from(u32::MAX)) as u32
    };
    let by_width = (w, scale(ph, w, pw));
    let by_height = (scale(pw, h, ph), h);
    let scaled = match position {
        Position::Centre => picture,
        Position::Fill if wide => by_width,
        Position::Fill => by_height,
        Position::Fit if wide => by_height,
        Position::Fit => by_width,
    };
    // one direction: (start in the picture, start on the screen, length)
    let axis = |scaled: u32, screen: u32| {
        if scaled >= screen {
            ((scaled - screen) / 2, 0, screen)
        } else {
            (0, (screen - scaled) / 2, scaled)
        }
    };
    let (x, y) = (axis(scaled.0, w), axis(scaled.1, h));
    Some(Placement { scaled, from: (x.0, y.0), at: (x.1, y.1), size: (x.2, y.2) })
}
