//! What the Display page works out, apart from the drawing (docs/system/settings.md, "Display"). Pure logic, tested on
//! the host by `tools/test-input.sh`.

/// The interface sizes with their names, in the order the page shows them.
pub const SIZES: [(i32, &str); 4] = [(90, "More space"), (100, "Default"), (125, "Larger"), (150, "Largest")];
/// A size that leaves less of the screen than this, in logical pixels, is not offered (include/winscale.h).
const MIN_W: i32 = 800;
const MIN_H: i32 = 600;

/// The logical size of a screen of `real` pixels at `percent`, rounded down.
pub fn logical(real: (i32, i32), percent: i32) -> (i32, i32) {
    (real.0 * 100 / percent, real.1 * 100 / percent)
}

/// The sizes offered on a screen of `real` pixels. 100 % is what every screen has, so it is always there.
pub fn offered(real: (i32, i32)) -> impl Iterator<Item = (i32, &'static str)> {
    SIZES.into_iter().filter(move |&(p, _)| {
        let (w, h) = logical(real, p);
        p == 100 || (w >= MIN_W && h >= MIN_H)
    })
}

/// The size in use when the setting says `value`: a value that is no size, or one this screen does not offer,
/// means 100.
pub fn chosen(value: i32, real: (i32, i32)) -> i32 {
    if offered(real).any(|(p, _)| p == value) {
        value
    } else {
        100
    }
}
