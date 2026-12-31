//! The visible part of a picture, computed once and copied to the window until something changes.

use alloc::vec::Vec;
use c3pixel::adjust::{self, Adjust};
use c3pixel::{resample, Image, Picture, Rect};
use photos_core::view::Placement;

/// Everything the computed pixels depend on.
#[derive(Clone, Copy, PartialEq)]
struct Key {
    /// Changes when the pixels of the picture do.
    generation: u32,
    scaled: (u32, u32),
    window: Rect,
    ground: u32,
    adjust: Adjust,
}

#[derive(Default)]
pub struct Canvas {
    key: Option<Key>,
    px: Vec<u32>,
    version: u32,
}

impl Canvas {
    /// The pixels of `placement.window` and a number that changes with them. `ground` shows through where
    /// the picture is transparent; `adjust` is a change of colors that is not yet part of the picture.
    /// None when there is nothing to show.
    pub fn pixels(&mut self, src: &Picture, placement: &Placement, ground: u32, adjust: Adjust, generation: u32) -> Option<(&[u32], u32)> {
        let key = Key { generation, scaled: placement.scaled, window: placement.window, ground, adjust };
        if self.key != Some(key) {
            self.key = None;
            let frame = src.image.frame();
            let mut image: Image = resample::window(&frame, src.alpha, placement.scaled, placement.window).ok()?;
            if src.alpha {
                image = Picture { image, alpha: true }.flatten(ground);
            }
            if adjust != Adjust::default() {
                adjust::apply(&mut image, &adjust);
            }
            self.px.clear();
            self.px.try_reserve(image.pixels().len()).ok()?;
            self.px.extend_from_slice(image.pixels());
            self.version = self.version.wrapping_add(1);
            self.key = Some(key);
        }
        Some((&self.px, self.version))
    }
}
