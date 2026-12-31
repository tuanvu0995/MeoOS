//! The volume of the film's sound: the level the user set and whether it is muted.

use alloc::format;
use alloc::string::String;

/// What Up and Down change the level by.
pub const STEP: i32 = 5;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Volume {
    level: u8,
    muted: bool,
}

impl Default for Volume {
    fn default() -> Volume {
        Volume { level: 100, muted: false }
    }
}

impl Volume {
    /// What is heard, and what the slider shows: 0 to 100.
    pub fn shown(self) -> u8 {
        if self.muted {
            0
        } else {
            self.level
        }
    }

    /// Set what the slider shows; this ends a mute.
    pub fn set(&mut self, percent: i32) {
        *self = Volume { level: percent.clamp(0, 100) as u8, muted: false };
    }

    pub fn step(&mut self, by: i32) {
        self.set(i32::from(self.shown()) + by);
    }

    /// A click on the icon: mute, or go back to the level from before.
    pub fn toggle_mute(&mut self) {
        self.muted = !self.muted;
    }

    /// The level and whether it is muted, for the message that stores them.
    pub fn parts(self) -> (u8, bool) {
        (self.level, self.muted)
    }

    pub fn from_parts(level: u8, muted: bool) -> Volume {
        Volume { level: level.min(100), muted }
    }

    /// The line that is stored.
    pub fn save(self) -> String {
        format!("{} {}\n", self.level, u8::from(self.muted))
    }

    /// The stored line; anything else gives the default.
    pub fn load(text: &str) -> Volume {
        let mut words = text.split_ascii_whitespace().map(str::parse::<u8>);
        match (words.next(), words.next()) {
            (Some(Ok(level @ 0..=100)), Some(Ok(muted @ 0..=1))) => Volume { level, muted: muted == 1 },
            _ => Volume::default(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mute_keeps_the_level_and_a_change_ends_it() {
        let mut v = Volume::default();
        v.step(-STEP);
        v.toggle_mute();
        assert_eq!(v.shown(), 0);
        v.toggle_mute();
        assert_eq!(v.shown(), 95);
        v.toggle_mute();
        v.step(STEP);
        assert_eq!(v.shown(), 5);
        v.set(300);
        assert_eq!(v.shown(), 100);
    }

    #[test]
    fn stored_and_loaded() {
        let mut v = Volume::default();
        v.set(40);
        v.toggle_mute();
        assert_eq!(Volume::load(&v.save()), v);
        for wrong in ["", "101 0", "40", "a b", "40 2"] {
            assert_eq!(Volume::load(wrong), Volume::default(), "{wrong}");
        }
    }
}
