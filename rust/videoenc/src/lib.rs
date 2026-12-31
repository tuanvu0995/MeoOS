//! XRGB8888 pictures to VP8 packets, for screen recording. The encoder is libvpx's, a C library in third_party that
//! build.rs compiles; this crate converts the colours and is its safe wrapper.
#![no_std]

extern crate alloc;

pub mod yuv;

use alloc::vec::Vec;
use core::ffi::c_int;
use core::ptr::NonNull;
use yuv::I420;

/// Largest width and height VP8 can write in a key frame.
pub const MAX_SIDE: usize = 16383;

#[repr(C)]
struct Handle {
    _private: [u8; 0],
}

extern "C" {
    fn ve_open(width: c_int, height: c_int, kbit_per_second: c_int) -> *mut Handle;
    #[allow(clippy::too_many_arguments)]
    fn ve_encode(e: *mut Handle, width: c_int, height: c_int, y: *mut u8, u: *mut u8, v: *mut u8, time_ms: i64,
        duration_ms: u32, keyframe: c_int, packet: *mut *const u8, size: *mut usize, key: *mut c_int) -> c_int;
    fn ve_close(e: *mut Handle);
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// A side of zero or above `MAX_SIDE`, or a picture of another size than the encoder was opened for.
    Size,
    /// The encoder could not be set up or failed: most likely no memory.
    Failed,
}

/// One packet of the stream. It borrows the encoder's memory.
pub struct Packet<'a> {
    pub data: &'a [u8],
    pub key: bool,
}

/// An encoder for one recording; every picture has the same size.
pub struct Encoder {
    handle: NonNull<Handle>,
    width: usize,
    height: usize,
    picture: I420,
}

impl Encoder {
    pub fn open(width: usize, height: usize, kbit_per_second: u32) -> Result<Encoder, Error> {
        if width == 0 || height == 0 || width > MAX_SIDE || height > MAX_SIDE {
            return Err(Error::Size);
        }
        let picture = I420::new(width, height).ok_or(Error::Failed)?;
        let handle = unsafe { ve_open(width as c_int, height as c_int, kbit_per_second.clamp(100, 100_000) as c_int) };
        NonNull::new(handle).map(|handle| Encoder { handle, width, height, picture }).ok_or(Error::Failed)
    }

    /// Encode `pixels` (`width * height` of them), shown from `time_ms` for `duration_ms`. Times must grow.
    pub fn encode(&mut self, pixels: &[u32], time_ms: u64, duration_ms: u32, keyframe: bool) -> Result<Option<Packet<'_>>, Error> {
        if pixels.len() != self.width * self.height {
            return Err(Error::Size);
        }
        self.picture.fill(pixels);
        let (mut data, mut size, mut key) = (core::ptr::null(), 0usize, 0);
        let planes = &mut self.picture;
        let failed = unsafe {
            ve_encode(self.handle.as_ptr(), self.width as c_int, self.height as c_int, planes.y.as_mut_ptr(),
                planes.u.as_mut_ptr(), planes.v.as_mut_ptr(), time_ms as i64, duration_ms.max(1), c_int::from(keyframe),
                &mut data, &mut size, &mut key)
        };
        if failed != 0 {
            return Err(Error::Failed);
        }
        // SAFETY: the packet stays as it is until the next call, which the borrow of `self` delays
        Ok((size > 0).then(|| Packet { data: unsafe { core::slice::from_raw_parts(data, size) }, key: key != 0 }))
    }
}

impl Drop for Encoder {
    fn drop(&mut self) {
        unsafe { ve_close(self.handle.as_ptr()) }
    }
}

pub(crate) fn zeroed(n: usize) -> Option<Vec<u8>> {
    let mut v = Vec::new();
    v.try_reserve_exact(n).ok()?;
    v.resize(n, 0);
    Some(v)
}
