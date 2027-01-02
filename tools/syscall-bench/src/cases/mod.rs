//! The cases, in the order of docs/kernel/syscall-performance.md: baseline, then by how much a browser uses them.

mod files;
mod ipc;
mod memory;
mod process;
mod sync;
mod trivial;
mod wait;

use crate::measure::{Config, Report};
use crate::sys::Result;
use wait::{Sleep, Wait};

pub struct Case {
    pub name: &'static str,
    pub run: fn(&Config) -> Result<Report>,
}

macro_rules! cases {
    ($($name:literal => $run:expr,)*) => { &[$(Case { name: $name, run: $run }),*] };
}

pub const ALL: &[Case] = cases! {
    "getpid" => trivial::getpid,
    "clock_gettime" => trivial::clock_gettime,
    "sched_yield" => trivial::sched_yield,
    "nanosleep_100us" => trivial::nanosleep_100us,

    "futex_wake_none" => sync::wake_none,
    "futex_wait_changed" => sync::wait_changed,
    "futex_pingpong" => sync::pingpong,
    "thread_create_join" => sync::create_join,

    "page_fault" => memory::page_fault,
    "mmap_munmap_64k" => memory::map_unmap,
    "mmap_touch_munmap_64k" => memory::map_touch_unmap,
    "mmap_munmap_1000_maps" => memory::map_unmap_crowded,
    "mprotect_rw_r_4k" => memory::protect_read_only,
    "mprotect_rw_rx_64k" => memory::protect_exec,
    "mprotect_rw_rx_64k_2threads" => memory::protect_exec_threads,
    "reserve_1g" => memory::reserve_1g,
    "reserve_16g" => memory::reserve_16g,
    "reserve_commit_64k" => memory::reserve_commit,
    "reserve_fixed_64k" => memory::reserve_fixed,
    "mprotect_256m_untouched" => memory::protect_untouched,
    "mmap_file_64k" => memory::map_file,
    "memfd_map_1m" => memory::memfd,

    "unix_roundtrip_64" => ipc::unix_roundtrip,
    "unix_seqpacket_roundtrip_64" => ipc::seqpacket_roundtrip,
    "unix_pingpong_64" => ipc::unix_pingpong,
    "unix_pass_fd" => ipc::pass_fd,
    "unix_stream_mb_s" => ipc::unix_stream,
    "pipe_pingpong" => ipc::pipe_pingpong,
    "pipe_mb_s" => ipc::pipe_stream,

    "eventfd_write_read" => wait::eventfd,
    "ppoll_ready_1" => wait::ppoll_1,
    "ppoll_ready_24" => wait::ppoll_24,
    "epoll_wait_ready_1" => wait::epoll_1,
    "epoll_wait_ready_24" => wait::epoll_24,
    // from few threads to many: MeoOS does not give the task slots of ended threads back to its scans, so a case
    // that runs after a crowded one pays for that crowd too
    "eventfd_wake" => |c| wait::wake_among(c, Wait::Read, 0, Sleep::Futex),
    "ppoll_wake" => |c| wait::wake_among(c, Wait::Ppoll, 0, Sleep::Futex),
    "epoll_wake" => |c| wait::wake_among(c, Wait::Epoll, 0, Sleep::Futex),
    "eventfd_wake_10_pollers" => |c| wait::wake_among(c, Wait::Read, 10, Sleep::Ppoll),
    "eventfd_wake_10_threads" => |c| wait::wake_among(c, Wait::Read, 10, Sleep::Futex),
    "ppoll_wake_10_threads" => |c| wait::wake_among(c, Wait::Ppoll, 10, Sleep::Futex),
    "epoll_wake_10_threads" => |c| wait::wake_among(c, Wait::Epoll, 10, Sleep::Futex),
    "eventfd_wake_100_pollers" => |c| wait::wake_among(c, Wait::Read, 100, Sleep::Ppoll),
    "eventfd_wake_100_threads" => |c| wait::wake_among(c, Wait::Read, 100, Sleep::Futex),
    "ppoll_wake_100_threads" => |c| wait::wake_among(c, Wait::Ppoll, 100, Sleep::Futex),
    "epoll_wake_100_threads" => |c| wait::wake_among(c, Wait::Epoll, 100, Sleep::Futex),
    "getpid_256_threads" => wait::getpid_crowded,
    "eventfd_write_read_256_threads" => wait::eventfd_crowded,
    "ppoll_ready_1_256_threads" => wait::ppoll_crowded,
    "eventfd_wake_500_threads" => |c| wait::wake_among(c, Wait::Read, 500, Sleep::Futex),
    "ppoll_wake_500_threads" => |c| wait::wake_among(c, Wait::Ppoll, 500, Sleep::Futex),
    "epoll_wake_500_threads" => |c| wait::wake_among(c, Wait::Epoll, 500, Sleep::Futex),
    "eventfd_wake_500_pollers" => |c| wait::wake_among(c, Wait::Read, 500, Sleep::Ppoll),
    "ppoll_wake_500_pollers" => |c| wait::wake_among(c, Wait::Ppoll, 500, Sleep::Ppoll),
    "epoll_wake_500_pollers" => |c| wait::wake_among(c, Wait::Epoll, 500, Sleep::Ppoll),

    "open_close" => files::open_close,
    "stat" => files::stat,
    "fstat" => files::fstat,
    "pread_4k" => files::pread,
    "pwrite_4k" => files::pwrite,
    "write_fsync_4k" => files::write_fsync,
    "file_read_mb_s" => files::read_stream,

    "fork_exit_wait" => process::fork,
    "fork_exec_wait" => process::fork_exec,
};
