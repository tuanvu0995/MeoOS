//! c3pixel: pixel buffers and image formats shared by apps that handle pictures (Capture today, Camera
//! later). `no_std` with `alloc`, no dependencies, no floating point, no `unsafe`, no kernel calls: every
//! function is pure, so the whole crate is tested on the host (`cargo test`).
//!
//! Layout: `frame` holds the buffer types every format works on, `scale` resizes them, and each pixel or file
//! format has one module of its own. A new format is a new module beside them and changes none of the
//! existing ones.
//!
//! | Module | Content |
//! |---|---|
//! | `xrgb` | XRGB8888 pixel helpers |
//! | `png` | PNG encoder (`deflate` is the compressor behind it) |
//! | `yuv` | YUY2 webcam frames to XRGB8888 (with optional mirror) and to I420 |
//! | `jpeg_enc` | baseline JPEG encoder, from XRGB8888 or YUY2 |
//! | `mjpeg` | makes a webcam MJPEG frame a valid JPEG file (inserts missing Huffman tables); no decoding |
//! | `jpeg_dec` | baseline JPEG decoder to XRGB8888 (webcam MJPEG frames); `jpeg_dec::photo`: progressive and large files, decoding at a smaller size |
//! | `png_dec`, `bmp`, `gif` | decoders for the other picture files |
//! | `file` | recognises a picture file and decodes it with the right decoder |
//! | `picture` | a decoded picture that may be transparent; the limits decoders obey |
//! | `exif` | orientation, camera and date of a photo |
//! | `orient`, `resample`, `adjust`, `draw` | turning, resizing in both directions, colour changes, shapes |
//!
//! The pixel format between modules is XRGB8888: one `u32` per pixel, `0x00RRGGBB`, the top byte ignored.
//! It is what the display server composes and what window surfaces hold. See docs/apps/capture-design.md.
#![cfg_attr(not(test), no_std)]
#![forbid(unsafe_code)]

extern crate alloc;

pub mod adjust;
pub mod bmp;
pub mod deflate;
pub mod draw;
pub mod exif;
pub mod file;
pub mod frame;
pub mod gif;
pub mod jpeg_dec;
pub mod jpeg_enc;
mod jpeg_tables;
pub mod mjpeg;
pub mod orient;
pub mod picture;
pub mod png;
pub mod png_dec;
pub mod resample;
pub mod scale;
pub mod xrgb;
pub mod yuv;

pub use frame::{Frame, Image, Rect};
pub use picture::Picture;
