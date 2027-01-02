//! A Vulkan program that is a meokit app, all in Rust: `no_std`, `ash` through the crate meovk, linked against
//! glibc and the Vulkan loader of the package meo-vulkan (docs/graphics/vulkan-package.md). The GPU draws a turning
//! triangle into the images of a swapchain on the window's surface.
//!
//! `vk-triangle [seconds [width height [pause|nowait]]]`: a 320x320 window that stays until it is closed, unless
//! said otherwise (0 seconds: until it is closed), one frame per screen frame (present mode FIFO). To measure the
//! rate, "pause" and "nowait" present without waiting (IMMEDIATE), with and without a pause of 8 ms.
#![no_std]

extern crate alloc;

mod render;
mod shaders;

use alloc::string::String;
use alloc::vec::Vec;
use meovk::ash::vk;
use meovk::{now_ms, sleep_ms, Event, Window};

meokit::app_manifest!([meokit::sandbox::Permission::Gpu]);
meokit::app!(run);

fn run(args: Vec<String>) {
    let number = |i: usize, or: u32| args.get(i).and_then(|a| a.parse().ok()).unwrap_or(or);
    let seconds = number(1, 0);
    let (width, height) = (number(2, 320).clamp(1, 4096), number(3, 320).clamp(1, 4096));
    let (mode, pause) = match args.get(4).map(String::as_str) {
        Some("pause") => (vk::PresentModeKHR::IMMEDIATE, 8),
        Some("nowait") => (vk::PresentModeKHR::IMMEDIATE, 0),
        _ => (vk::PresentModeKHR::FIFO, 0),
    };
    if let Err(e) = show(seconds, width, height, mode, pause) {
        meokit::println!("vk-triangle FAIL: {}", e);
        meokit::sys::exit(1);
    }
}

fn show(seconds: u32, width: u32, height: u32, mode: vk::PresentModeKHR, pause: u32) -> Result<(), render::Error> {
    let asked = now_ms();
    let mut window = Window::new(c"Vulkan triangle", width, height).ok_or(render::Error::Other("no window"))?;
    let mut triangle = render::Triangle::new(&window, mode)?;
    let start = now_ms();
    let mut frames = 0u32;
    'frames: loop {
        let elapsed = now_ms().wrapping_sub(start);
        if seconds != 0 && elapsed >= seconds.saturating_mul(1000) {
            break;
        }
        while let Some(event) = window.poll() {
            match event {
                Event::Close => break 'frames,
                Event::Resized => meokit::println!("vk-triangle: the window was resized"),
                Event::RawMotion(..) | Event::LockEnded => {}
            }
        }
        if window.minimized() {
            sleep_ms(100);
            continue;
        }
        // no size: the window's size changed in between, or the window is gone and its close event is on the way
        let Some((w, h)) = triangle.draw(elapsed as f32 / 1000.0)? else {
            sleep_ms(10);
            continue;
        };
        if frames == 0 {
            meokit::println!("vk-triangle: first frame {} ms after the start, window {}x{}", now_ms().wrapping_sub(asked), w, h);
        }
        frames += 1;
        if pause > 0 {
            sleep_ms(pause);
        }
    }
    let ms = now_ms().wrapping_sub(start).max(1);
    meokit::println!("vk-triangle: {} frames in {} ms, {} a second", frames, ms, frames as u64 * 1000 / ms as u64);
    Ok(())
}
