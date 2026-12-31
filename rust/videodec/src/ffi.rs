//! The declarations of src/glue.c.
use core::ffi::{c_int, c_void};

pub const OK: c_int = 0;
pub const NONE: c_int = 1;
pub const DAMAGED: c_int = 2;
pub const TOO_LARGE: c_int = 3;

#[repr(C)]
pub struct Picture {
    pub plane: [*const c_void; 3],
    pub stride: [usize; 2],
    pub time: i64,
    pub width: u32,
    pub height: u32,
    pub bits: u32,
    pub half_width: u32,
    pub half_height: u32,
    pub matrix: u32,
    pub full_range: u32,
}

/// The decoder's state, only ever used through a pointer.
#[repr(C)]
pub struct Handle {
    _private: [u8; 0],
}

extern "C" {
    pub fn vd_open(codec: c_int, threads: c_int) -> *mut Handle;
    pub fn vd_close(d: *mut Handle);
    pub fn vd_flush(d: *mut Handle);
    pub fn vd_send(d: *mut Handle, packet: *const u8, size: usize, time: i64) -> c_int;
    pub fn vd_next(d: *mut Handle, out: *mut Picture) -> c_int;
}
