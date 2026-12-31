//! The `archive-tool` program (a process of its own) behind tar, gzip, gunzip, zcat, zip and unzip: see
//! src/apps/arctool. Exit codes: 0 success, 1 failure, 2 wrong usage.
#![no_std]
#![no_main]

#[no_mangle]
pub unsafe extern "C" fn main(argc: core::ffi::c_int, argv: *const *const core::ffi::c_char) -> core::ffi::c_int {
    c3apps::apps::arctool::main(&meokit::sys::args(argc, argv))
}
