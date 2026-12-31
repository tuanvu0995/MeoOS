//! The `trash-clean` program (a process of its own): see src/apps/trashclean.rs. Its result is the exit code.
#![no_std]
#![no_main]

#[no_mangle]
pub unsafe extern "C" fn main(argc: core::ffi::c_int, argv: *const *const core::ffi::c_char) -> core::ffi::c_int {
    c3apps::apps::trashclean::main(meokit::sys::args(argc, argv))
}
