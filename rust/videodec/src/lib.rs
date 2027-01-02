//! AV1, VP9 and VP8 packets to pictures.
//!
//! The decoders are dav1d and libvpx, C libraries in third_party that build.rs compiles. This crate is their safe
//! wrapper; docs/apps/video-decoding.md has the reasons, the sizes and what the libraries need from the system.
#![no_std]

extern crate alloc;

mod ffi;
pub mod poster;

use c3video::{Matrix, Picture, Plane, Samples};
use core::ffi::{c_int, c_void};
use core::fmt;
use core::mem::MaybeUninit;
use core::ptr::NonNull;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Codec {
    // the numbers are those of src/glue.c
    Av1 = 0,
    Vp8 = 1,
    Vp9 = 2,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// This packet cannot be decoded. Pictures may be missing or wrong until the next key frame.
    Damaged,
    /// The picture has more than 8192 x 4352 pixels.
    TooLarge,
    NoMemory,
}

impl core::error::Error for Error {}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        f.write_str(match self {
            Error::Damaged => "damaged video data",
            Error::TooLarge => "picture too large",
            Error::NoMemory => "out of memory",
        })
    }
}

fn error(code: c_int) -> Error {
    match code {
        ffi::DAMAGED => Error::Damaged,
        ffi::TOO_LARGE => Error::TooLarge,
        _ => Error::NoMemory,
    }
}

/// The most threads a decoder is given.
pub const MAX_THREADS: usize = 4;

/// A picture and the time that `send` was given with its packet.
#[derive(Clone, Copy, Debug)]
pub struct Shown<'a> {
    pub time: i64,
    pub picture: Picture<'a>,
}

/// A decoder for one track. For every packet: `send`, then `next` until it returns `None`.
pub struct Decoder {
    handle: NonNull<ffi::Handle>,
}

// The C side keeps everything in the handle and has no thread-local state; its threads are its own.
unsafe impl Send for Decoder {}

impl Decoder {
    /// A decoder that works in the caller's thread alone. The set-up data of the container is not needed: the
    /// streams repeat it in every key frame.
    pub fn open(codec: Codec) -> Result<Decoder, Error> {
        Decoder::open_threaded(codec, 1)
    }

    /// As `open`, with up to `threads` threads (1 to `MAX_THREADS`) for AV1 and VP9. The decoder makes them here or
    /// with its first packets and joins them when it is dropped. The pictures are the same, one for one.
    pub fn open_threaded(codec: Codec, threads: usize) -> Result<Decoder, Error> {
        let threads = threads.clamp(1, MAX_THREADS) as c_int;
        let handle = unsafe { ffi::vd_open(codec as c_int, threads) };
        NonNull::new(handle).map(|handle| Decoder { handle }).ok_or(Error::NoMemory)
    }

    /// Give it a packet, whole and in decoding order. Pictures not yet taken from the packet before are lost.
    pub fn send(&mut self, packet: &[u8], time: i64) -> Result<(), Error> {
        match unsafe { ffi::vd_send(self.handle.as_ptr(), packet.as_ptr(), packet.len(), time) } {
            ffi::OK => Ok(()),
            code => Err(error(code)),
        }
    }

    /// The next picture in showing order. It borrows the decoder's memory: convert or copy it before going on.
    #[allow(clippy::should_implement_trait)] // an iterator cannot lend its items
    pub fn next(&mut self) -> Result<Option<Shown<'_>>, Error> {
        let mut raw = MaybeUninit::uninit();
        let raw = match unsafe { ffi::vd_next(self.handle.as_ptr(), raw.as_mut_ptr()) } {
            // SAFETY: filled in when the result is OK
            ffi::OK => unsafe { raw.assume_init() },
            ffi::NONE => return Ok(None),
            code => return Err(error(code)),
        };
        // SAFETY: the planes stay as they are until the next call on this decoder, which the borrow of `self` delays
        let picture = unsafe { borrow(&raw) }.ok_or(Error::Damaged)?;
        Ok(Some(Shown { time: raw.time, picture }))
    }

    /// Forget all earlier packets. Call it after a jump, then go on with a key frame.
    pub fn flush(&mut self) {
        unsafe { ffi::vd_flush(self.handle.as_ptr()) }
    }
}

impl Drop for Decoder {
    fn drop(&mut self) {
        unsafe { ffi::vd_close(self.handle.as_ptr()) }
    }
}

/// # Safety
/// The planes of `raw` must hold the picture that its numbers describe, for as long as `'a`.
unsafe fn borrow<'a>(raw: &ffi::Picture) -> Option<Picture<'a>> {
    let (width, height) = (raw.width as usize, raw.height as usize);
    let mut picture = Picture {
        width,
        height,
        luma: plane(raw.plane[0], raw.stride[0], width, height, raw.bits)?,
        chroma: None,
        half_width: raw.half_width != 0,
        half_height: raw.half_height != 0,
        matrix: Matrix::from_code(raw.matrix, height),
        full_range: raw.full_range != 0,
    };
    if !raw.plane[1].is_null() {
        let (w, h) = picture.chroma_size();
        let chroma = |i: usize| plane(raw.plane[i], raw.stride[1], w, h, raw.bits);
        picture.chroma = Some([chroma(1)?, chroma(2)?]);
    }
    Some(picture)
}

/// # Safety
/// As for `borrow`: `height` rows of `width` samples, `stride` bytes apart.
unsafe fn plane<'a>(data: *const c_void, stride: usize, width: usize, height: usize, bits: u32) -> Option<Plane<'a>> {
    let size = if bits > 8 { 2 } else { 1 };
    let stride = stride / size;
    if data.is_null() || width == 0 || height == 0 || stride < width || !(8..=14).contains(&bits) {
        return None;
    }
    // the last row may end before a whole stride
    let len = (height - 1).checked_mul(stride)?.checked_add(width)?;
    let samples = if size == 2 {
        Samples::Wide(core::slice::from_raw_parts(data.cast(), len), bits as u8)
    } else {
        Samples::Bits8(core::slice::from_raw_parts(data.cast(), len))
    };
    Some(Plane { samples, stride })
}
