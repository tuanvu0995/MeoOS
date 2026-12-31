//! Starting processes the Linux way. MeoOS starts programs with a call of its own, so these report "unsupported"
//! there until it can.

use crate::measure::{self, Config, Report};
use crate::sys::{call, nr, raw, Result};
use std::ffi::CString;

const SIGCHLD: u64 = 17;

/// A child that runs `child`, which must only make system calls; the parent waits for its end.
fn fork_wait(child: impl Fn()) -> Result<()> {
    // SAFETY: clone with SIGCHLD alone is fork(). The child of a program with one thread may go on; it only
    // makes system calls and ends.
    let pid = unsafe { call(nr::CLONE, [SIGCHLD, 0, 0, 0, 0]) }?;
    if pid == 0 {
        child();
        // SAFETY: ends the child.
        unsafe { raw(nr::EXIT_GROUP, [127, 0, 0, 0, 0, 0]) };
    }
    let mut status = 0i32;
    // SAFETY: the call writes the status.
    unsafe { call(nr::WAIT4, [pid, &mut status as *mut i32 as u64, 0, 0]) }?;
    if status == 0 { Ok(()) } else { Err(10 /* ECHILD: the child failed */) }
}

pub fn fork(config: &Config) -> Result<Report> {
    measure::each(config, 1, || {
        fork_wait(|| {
            // SAFETY: ends the child.
            unsafe { raw(nr::EXIT_GROUP, [0; 6]) };
        })
    })
}

/// Start this program again, which ends at once.
pub fn fork_exec(config: &Config) -> Result<Report> {
    let program = CString::new(config.program.as_str()).map_err(|_| 22)?;
    let exit = c"--exit";
    let argv = [program.as_ptr(), exit.as_ptr(), std::ptr::null()];
    let envp = [std::ptr::null::<u8>()];
    measure::each(config, 1, || {
        fork_wait(|| {
            // SAFETY: the path and both lists are terminated and outlive the call.
            unsafe { raw(nr::EXECVE, [program.as_ptr() as u64, argv.as_ptr() as u64, envp.as_ptr() as u64, 0, 0, 0]) };
        })
    })
}
