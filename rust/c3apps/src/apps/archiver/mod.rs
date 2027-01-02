//! Archiver: shows what is in an archive, extracts it, and compresses files into a zip file. All format code is
//! in rust/archive. See docs/apps/archiver.md.
//!
//!     archiver ARCHIVE                  the window with the contents
//!     archiver extract ARCHIVE          extract beside the archive, then end
//!     archiver compress PATH...         make PATH.zip, or Archive.zip for several, then end

mod browse;
mod job;
mod listing;
mod window;

use crate::arcfs;
use crate::arcpath;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::c_int;
use job::{Job, Report};
use meokit::{fs, sys};

extern "C" {
    // user/include/c3os.h
    fn getppid() -> c_int;
}

/// The lines of /proc/procs as (PID, SYSTEM).
fn process_list() -> Vec<(u32, bool)> {
    let Ok(text) = fs::read_to_string("/proc/procs") else { return Vec::new() };
    let mut lines = text.lines();
    let header: Vec<&str> = lines.next().unwrap_or("").split(' ').collect();
    let column = |name| header.iter().position(|&h| h == name);
    let (Some(pid), Some(system)) = (column("PID"), column("SYSTEM")) else { return Vec::new() };
    lines
        .filter_map(|line| {
            let fields: Vec<&str> = line.split(' ').collect();
            Some((fields.get(pid)?.parse().ok()?, *fields.get(system)? == "1"))
        })
        .collect()
}

/// The processes that are running; empty when the list cannot be read.
fn processes() -> Vec<u32> {
    process_list().into_iter().map(|(pid, _)| pid).collect()
}

/// Whether another program may have started this one: an app that is not part of the system may not, because it
/// could make the Archiver read and write where the app itself must not. A parent that is no process is the
/// system (the shell or the desktop).
fn started_by_system() -> bool {
    let parent = unsafe { getppid() } as u32;
    process_list().iter().all(|&(pid, system)| pid != parent || system)
}

/// Runs a job to its end: without a window when that takes less than a second.
fn perform(job: Result<Job, Report>) -> i32 {
    let report = match job {
        Err(report) => Some(report),
        Ok(mut job) => match job.run(browse::QUIET_MS) {
            Some(report) => report,
            None => window::progress(None, &mut job),
        },
    };
    match report {
        Some(report) => {
            window::message(None, &report);
            1
        }
        None => 0,
    }
}

/// The exit code: 0 success, 1 failure or something left out, 2 wrong usage.
pub fn main(args: &[String]) -> i32 {
    if !started_by_system() {
        sys::print("archiver: only the system may start it\n");
        return 1;
    }
    let cwd = arcfs::current_dir();
    let paths: Vec<String> = args.iter().skip(2).map(|p| arcpath::absolute(&cwd, p)).collect();
    match (args.get(1).map(String::as_str), &paths[..]) {
        (Some("extract"), [archive]) => perform(Job::extract(archive, "", Vec::new())),
        (Some("compress"), [_, ..]) => perform(Job::compress(&paths)),
        (Some(archive), []) if archive != "extract" && archive != "compress" => {
            browse::run(&arcpath::absolute(&cwd, archive))
        }
        _ => {
            sys::print("usage: archiver ARCHIVE | archiver extract ARCHIVE | archiver compress PATH...\n");
            2
        }
    }
}
