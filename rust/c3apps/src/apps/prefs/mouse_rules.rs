//! How the sliders of the Mouse page stand for the settings (docs/ui/pointer.md). Pure logic, tested on the host by
//! `tools/test-input.sh`.

/// A setting on a slider of 0 to 100: its values at the left end, in the middle and at the right end.
#[derive(Clone, Copy)]
pub struct Range(pub i32, pub i32, pub i32);

/// The ranges are those of include/pointer.h. A speed of 100 % is in the middle, so that both directions have
/// room: one half makes a fast mouse slower, the other a slow one faster.
pub const SPEED: Range = Range(10, 100, 400);
pub const SCROLL: Range = Range(25, 100, 400);
pub const DOUBLE_MS: Range = Range(200, 550, 900);

impl Range {
    /// The value at `place` of the slider.
    pub fn value(self, place: i32) -> i32 {
        let place = place.clamp(0, 100);
        if place <= 50 {
            self.0 + ((self.1 - self.0) * place + 25) / 50
        } else {
            self.1 + ((self.2 - self.1) * (place - 50) + 25) / 50
        }
    }

    /// The place of the slider for `value`.
    pub fn place(self, value: i32) -> i32 {
        let value = value.clamp(self.0, self.2);
        if value <= self.1 {
            ((value - self.0) * 50 + (self.1 - self.0) / 2) / (self.1 - self.0)
        } else {
            50 + ((value - self.1) * 50 + (self.2 - self.1) / 2) / (self.2 - self.1)
        }
    }
}
