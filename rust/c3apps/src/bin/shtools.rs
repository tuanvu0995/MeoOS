//! The `shtools` program (a process of its own) behind diff, patch, cmp, expr and the other small commands
//! (proc/exec.c, aliases): see rust/shtools and docs/system/text-tools.md.
#![no_std]
#![no_main]

#[no_mangle]
pub unsafe extern "C" fn main(argc: core::ffi::c_int, argv: *const *const core::ffi::c_char) -> core::ffi::c_int {
    shtools::run(&mut c3apps::shtools_os::System, &meokit::sys::args(argc, argv))
}
