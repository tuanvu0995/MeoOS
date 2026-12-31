//! Stand-in for `std` in the Symphonia crates next to it (they say `extern crate c3std as std`). It holds only
//! what those crates use, and it is not meant for other code. See ../README.c3os.
#![no_std]
#![forbid(unsafe_code)]

pub extern crate alloc;

pub use alloc::{borrow, boxed, fmt, format, rc, slice, str, string, vec};
#[allow(deprecated)] // the primitive modules (core::i32 ...): Symphonia names them
pub use core::{
    any, array, ascii, cell, char, clone, cmp, convert, default, f32, f64, hash, hint, i32, i64, iter, marker, mem,
    num, ops, option, pin, ptr, result, time, u16, u32, u64, u8, usize,
};

pub mod io;
mod math;

pub mod error {
    pub use core::error::Error;
}

pub mod sync {
    pub use alloc::sync::*;
    pub use core::sync::*;
}

pub mod collections {
    pub use alloc::collections::*;
    pub use hashbrown::{HashMap, HashSet};
}

pub mod prelude {
    pub mod v1 {
        pub use crate::math::{F32Ext, F64Ext};
        pub use alloc::borrow::ToOwned;
        pub use alloc::boxed::Box;
        pub use alloc::string::{String, ToString};
        pub use alloc::vec::Vec;
        pub use alloc::{format, vec};
        pub use core::prelude::rust_2021::*;
    }
}
