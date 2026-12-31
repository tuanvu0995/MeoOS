//! The `ssh` program (a process of its own): see src/apps/ssh.rs. Its exit code is the remote command's
//! status, 255 when the connection or the login failed, 2 for a wrong command line.
#![no_std]
#![no_main]

#[no_mangle]
pub unsafe extern "C" fn main(argc: core::ffi::c_int, argv: *const *const core::ffi::c_char) -> core::ffi::c_int {
    let code = c3apps::apps::ssh::main(&mut c3apps::apps::ssh_proc::Process::new(), &meokit::sys::args(argc, argv));
    if code == c3apps::apps::ssh::USAGE {
        meokit::sys::print("usage: ssh [-p port] [-i keyfile] [-t|-T] [user@]host [command...]\n");
        return 2;
    }
    code
}
