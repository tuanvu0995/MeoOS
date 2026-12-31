//! The `archiver` program (a process of its own): see src/apps/archiver.
#![no_std]
#![no_main]

#[no_mangle]
pub unsafe extern "C" fn main(argc: core::ffi::c_int, argv: *const *const core::ffi::c_char) -> core::ffi::c_int {
    c3apps::apps::archiver::main(&meokit::sys::args(argc, argv))
}
