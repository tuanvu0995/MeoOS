/* What a restricted or a masked process may do (docs/security/sandbox-design.md, "Restricted processes"; docs/packages/helpers.md).
 * The table below is the whole of it: syscall_dispatch() answers -EPERM to every other call of such a process,
 * before any permission is looked at and before any exception for system apps, so it never reaches the sandbox and
 * the user is never asked. A new system call is closed to these processes until it is added here. */
#include "restrict.h"
#include "sandbox.h"               /* the numbers of the sandbox calls; no kernel types */
#include "share.h"                 /* the numbers of the sharing calls; no kernel types */
#include "dsp_core.h"      /* the OSS request numbers; a header only, also in a build without AUDIO=1 */

#define FIONBIO     0x5421
#define TIOCGWINSZ  0x5413
#define PROT_EXEC   4

/* the columns an entry is open to: the levels, and the processes that have a rights mask */
#define MASKED      (1u << PROC_UNRESTRICTED)
#define COMPUTE     (1u << PROC_COMPUTE)
#define PLAYER      (1u << PROC_PLAYER)
#define BOTH        (COMPUTE | PLAYER)
#define SERVER      (1u << PROC_SERVER)

/* the right a masked process needs for an entry; no name here: 0, every masked process has it */
#define FILES       PROC_NO_FILES
#define NET         PROC_NO_NET
#define WINDOWS     PROC_NO_WINDOWS
#define SPAWN       PROC_NO_SPAWN

/* what an entry also asks of the arguments */
enum { ANY, NO_EXEC, IOCTL_PLAIN, IOCTL_PLAYBACK, WIN_OP, NO_ADDRESS };

static const struct { uint16_t nr; uint8_t levels, rule, needs; } allowed[] = {
    /* memory and life. No new executable memory: every process is kept from writable and executable at once,
     * these also from making memory executable afterwards (NO_EXEC). A level maps no file either (sys_mmap): of
     * files only a memfd it holds gets mapped, never executable (memfd_mmap()) */
    { SYS_brk, BOTH }, { SYS_mmap, BOTH, NO_EXEC }, { SYS_munmap, BOTH }, { SYS_mprotect, BOTH, NO_EXEC },
    { SYS_madvise, BOTH }, { SYS_exit, BOTH }, { SYS_exit_group, BOTH }, { C3_set_tls, BOTH },
    { C3_batch, BOTH },                                         /* each call in a batch is checked by itself */
    /* descriptors it already has. What a PLAYER may have is checked when it restricts itself
     * (proc_fds_seal() in proc/proc.c): nothing writable but pipes and the playback stream */
    { SYS_read, BOTH }, { SYS_readv, BOTH }, { SYS_pread64, BOTH }, { SYS_preadv, BOTH }, { SYS_lseek, BOTH }, { SYS_fstat, BOTH },
    { SYS_write, BOTH }, { SYS_writev, BOTH }, { SYS_close, BOTH }, { SYS_fcntl, BOTH },
    { SYS_pwrite64, COMPUTE }, { SYS_pwritev, COMPUTE }, { SYS_ftruncate, COMPUTE }, { SYS_fallocate, COMPUTE }, { SYS_fsync, COMPUTE }, { SYS_fdatasync, COMPUTE },
    { SYS_dup, COMPUTE }, { SYS_dup3, COMPUTE },
    { SYS_ppoll, BOTH },                                        /* only says what a descriptor is ready for */
    { SYS_ioctl, COMPUTE, IOCTL_PLAIN },                        /* never the controls of a device */
    { SYS_ioctl, PLAYER, IOCTL_PLAYBACK },
    /* about itself */
    { SYS_getpid, BOTH }, { SYS_gettid, BOTH }, { SYS_getppid, BOTH }, { SYS_getuid, BOTH }, { SYS_geteuid, BOTH },
    { SYS_getgid, BOTH }, { SYS_getegid, BOTH }, { SYS_set_tid_address, BOTH }, { SYS_sched_yield, BOTH },
    { SYS_futex, BOTH }, { SYS_umask, BOTH }, { SYS_rt_sigaction, BOTH }, { SYS_rt_sigprocmask, BOTH },
    /* its own signals: rt_sigreturn, sigaltstack, sigpending, sigsuspend, sigtimedwait */
    /* raise(), abort() of a helper: itself only (send_to()). A player keeps being refused. */
    { SYS_kill, COMPUTE }, { SYS_tkill, COMPUTE }, { SYS_tgkill, COMPUTE },
    { 139, BOTH }, { 132, BOTH }, { 136, BOTH }, { 133, BOTH }, { 137, BOTH },
    { SYS_prlimit64, BOTH }, { SYS_getrlimit, BOTH }, { SYS_uname, BOTH },
    /* time and random numbers */
    { SYS_nanosleep, BOTH }, { SYS_clock_nanosleep, BOTH }, { SYS_clock_gettime, BOTH }, { SYS_clock_getres, BOTH },
    { SYS_gettimeofday, BOTH }, { SYS_getrandom, BOTH },
    /* a player: the windows it already has (the handlers refuse any other), and the system log, rate limited */
    { C3_time_format, PLAYER }, { C3_log, PLAYER },
    { C3_win_present, PLAYER }, { C3_win_wait, PLAYER }, { C3_win_surface, PLAYER }, { C3_win_close, PLAYER },
    { C3_win_surface_scaled, PLAYER },                          /* the toolkit's C3_win_surface at another interface size */
    { C3_win_ctl, PLAYER, WIN_OP },
    /* full screen for a window it has: the display server checks the rules (win_set_fullscreen()) */
    { C3_win_set_fullscreen, PLAYER },
    { C3_sbx_restrict, PLAYER },                                /* asking again changes nothing */
    /* a player: more threads of its own process, and what a thread library asks for them (the rest it uses,
     * futex, set_tid_address, sched_yield, exit and memory, is above). clone() makes a thread or nothing
     * (proc/thread.c): a restricted process gets no fork, vfork or execve from it, and clone3 does not
     * exist. The level is the process's, so a new thread is under it from its first instruction. At most PROC_THREADS_RESTRICTED threads */
    { SYS_clone, PLAYER }, { SYS_set_robust_list, PLAYER }, { SYS_sched_getaffinity, PLAYER },

    /* ---- a confined file server (proc/confine.c) ----
     * Its paths are checked against its folders by proc/syscall.c. No new socket, no ioctl, no signal. */
    { SYS_brk, SERVER }, { SYS_mmap, SERVER, NO_EXEC }, { SYS_munmap, SERVER }, { SYS_mprotect, SERVER, NO_EXEC },
    { SYS_madvise, SERVER }, { SYS_exit, SERVER }, { SYS_exit_group, SERVER }, { C3_set_tls, SERVER },
    { C3_batch, SERVER },
    { SYS_read, SERVER }, { SYS_readv, SERVER }, { SYS_pread64, SERVER }, { SYS_preadv, SERVER }, { SYS_lseek, SERVER }, { SYS_fstat, SERVER },
    { SYS_write, SERVER }, { SYS_writev, SERVER }, { SYS_close, SERVER }, { SYS_fcntl, SERVER }, { SYS_ppoll, SERVER },
    { SYS_pwrite64, SERVER }, { SYS_pwritev, SERVER }, { SYS_ftruncate, SERVER }, { SYS_fsync, SERVER }, { SYS_fdatasync, SERVER },
    { SYS_getpid, SERVER }, { SYS_gettid, SERVER }, { SYS_getuid, SERVER }, { SYS_geteuid, SERVER },
    { SYS_getgid, SERVER }, { SYS_getegid, SERVER }, { SYS_set_tid_address, SERVER }, { SYS_sched_yield, SERVER },
    { SYS_futex, SERVER }, { SYS_umask, SERVER }, { SYS_rt_sigaction, SERVER }, { SYS_rt_sigprocmask, SERVER },
    { 139, SERVER }, { SYS_uname, SERVER },
    { SYS_nanosleep, SERVER }, { SYS_clock_nanosleep, SERVER }, { SYS_clock_gettime, SERVER },
    { SYS_gettimeofday, SERVER }, { SYS_getrandom, SERVER }, { C3_time_format, SERVER }, { C3_log, SERVER },
    /* files below its folders */
    { SYS_openat, SERVER }, { SYS_newfstatat, SERVER }, { SYS_getdents64, SERVER }, { C3_readdir, SERVER },
    { C3_readdir2, SERVER },
    { SYS_mknodat, SERVER }, { SYS_mkdirat, SERVER }, { SYS_unlinkat, SERVER }, { SYS_renameat, SERVER }, { SYS_renameat2, SERVER },
    { SYS_linkat, SERVER }, { SYS_symlinkat, SERVER }, { SYS_statfs, SERVER },
    /* the listener it opened and what comes in on it: accept, accept4, recvfrom, sendto, setsockopt, shutdown */
    { 202, SERVER }, { 242, SERVER }, { 207, SERVER }, { 206, SERVER, NO_ADDRESS }, { 208, SERVER }, { 210, SERVER },
    /* the network as it is (which subnet is local), and what it reports about itself */
    { 0x1070, SERVER }, { C3_share_ready, SERVER }, { C3_share_visit, SERVER },

    /* ---- a process with a rights mask and no level ----
     * No new executable memory is not asked of it: the mask is about rights, not about code it may run. */
    { SYS_brk, MASKED }, { SYS_mmap, MASKED }, { SYS_munmap, MASKED }, { SYS_mprotect, MASKED }, { SYS_msync, MASKED },
    { SYS_madvise, MASKED }, { SYS_exit, MASKED }, { SYS_exit_group, MASKED }, { C3_set_tls, MASKED },
    { C3_batch, MASKED },
    /* descriptors it has, and new ones that reach nothing but itself and its children */
    { SYS_read, MASKED }, { SYS_readv, MASKED }, { SYS_pread64, MASKED }, { SYS_preadv, MASKED }, { SYS_lseek, MASKED }, { SYS_fstat, MASKED },
    { SYS_write, MASKED }, { SYS_writev, MASKED }, { SYS_close, MASKED }, { SYS_fcntl, MASKED },
    { SYS_pwrite64, MASKED }, { SYS_pwritev, MASKED }, { SYS_ftruncate, MASKED }, { SYS_fallocate, MASKED }, { SYS_fsync, MASKED }, { SYS_fdatasync, MASKED },
    { SYS_dup, MASKED }, { SYS_dup3, MASKED }, { SYS_pipe2, MASKED }, { SYS_eventfd2, MASKED }, { SYS_ppoll, MASKED },
    { SYS_ioctl, MASKED, IOCTL_PLAIN }, { SYS_ioctl, MASKED, IOCTL_PLAYBACK },
    /* about itself, time, random numbers, the log, its standing */
    { SYS_getpid, MASKED }, { SYS_gettid, MASKED }, { SYS_getppid, MASKED }, { SYS_getuid, MASKED },
    { SYS_geteuid, MASKED }, { SYS_getgid, MASKED }, { SYS_getegid, MASKED }, { SYS_set_tid_address, MASKED },
    { SYS_sched_yield, MASKED }, { SYS_futex, MASKED }, { SYS_umask, MASKED }, { SYS_rt_sigaction, MASKED },
    { SYS_rt_sigprocmask, MASKED }, { SYS_setpriority, MASKED },
    /* scheduling requests, of its own threads only (proc/sched_calls.c) */
    { SYS_sched_setparam, MASKED }, { SYS_sched_setscheduler, MASKED }, { SYS_sched_getscheduler, MASKED },
    { SYS_sched_getparam, MASKED }, { SYS_sched_setaffinity, MASKED }, { SYS_sched_getaffinity, MASKED },
    { SYS_sched_get_priority_max, MASKED }, { SYS_sched_get_priority_min, MASKED },
    { SYS_sched_setattr, MASKED }, { SYS_sched_getattr, MASKED },
    { 139, MASKED }, { 132, MASKED }, { 136, MASKED }, { 133, MASKED }, { 137, MASKED }, { 154, MASKED }, { 155, MASKED }, { 157, MASKED }, { SYS_getpriority, MASKED },
    { SYS_prlimit64, MASKED }, { SYS_getrlimit, MASKED }, { SYS_uname, MASKED }, { SYS_sysinfo, MASKED },
    { SYS_nanosleep, MASKED }, { SYS_clock_nanosleep, MASKED }, { SYS_clock_gettime, MASKED },
    { SYS_clock_getres, MASKED }, { SYS_gettimeofday, MASKED }, { SYS_getrandom, MASKED },
    { C3_time_format, MASKED }, { C3_log, MASKED },
    { C3_sbx_status, MASKED }, { C3_sbx_request, MASKED }, { C3_sbx_restrict, MASKED },
    { C3_drop_gpu, MASKED },                                     /* only ever takes away */
    /* its children: kill() checks itself whose task it is */
    { SYS_wait4, MASKED }, { SYS_kill, MASKED }, { SYS_tkill, MASKED }, { SYS_tgkill, MASKED },
    { C3_task_kill_serial, MASKED },
    { C3_spawn, MASKED, ANY, SPAWN },
    /* paths. Opening, looking at and testing one stay without the files right too, so that a helper can load its
     * interpreter and libraries: user_path() then lets it read its own package and nothing else */
    { SYS_openat, MASKED }, { SYS_openat2, MASKED }, { SYS_newfstatat, MASKED }, { SYS_faccessat, MASKED },
    { SYS_getdents64, MASKED, ANY, FILES }, { C3_readdir, MASKED, ANY, FILES },
    { C3_readdir2, MASKED, ANY, FILES }, { SYS_mkdirat, MASKED, ANY, FILES },
    { SYS_mknodat, MASKED, ANY, FILES },
    { SYS_unlinkat, MASKED, ANY, FILES }, { SYS_renameat, MASKED, ANY, FILES }, { SYS_renameat2, MASKED, ANY, FILES },
    { SYS_linkat, MASKED, ANY, FILES }, { SYS_symlinkat, MASKED, ANY, FILES },
    { SYS_fchmodat, MASKED, ANY, FILES }, { SYS_fchmodat2, MASKED, ANY, FILES }, { SYS_fchownat, MASKED, ANY, FILES }, { SYS_utimensat, MASKED, ANY, FILES }, { SYS_readlinkat, MASKED, ANY, FILES },
    { SYS_chdir, MASKED, ANY, FILES }, { SYS_fchdir, MASKED, ANY, FILES }, { SYS_getcwd, MASKED, ANY, FILES }, { SYS_statfs, MASKED, ANY, FILES },
    { SYS_sync, MASKED, ANY, FILES }, { C3_trash, MASKED, ANY, FILES }, { C3_sbx_info, MASKED, ANY, FILES },
    /* sockets: socket() to shutdown() (198 to 210), sendmsg, recvmsg, accept4. Every masked process has them:
     * one without the network is refused by family where sockets are made and used (syscall_dispatch() for the calls
     * that need the network permission, proc_no_net() in the socket layer), and local sockets stay open to it. A network socket cannot be handed to another process (its family has no ref),
     * so none reaches a process that may not make one */
    { 198, MASKED }, { 199, MASKED }, { 200, MASKED }, { 201, MASKED }, { 202, MASKED }, { 203, MASKED },
    { 204, MASKED }, { 205, MASKED }, { 206, MASKED }, { 207, MASKED }, { 208, MASKED }, { 209, MASKED },
    { 210, MASKED }, { 211, MASKED }, { 212, MASKED }, { 242, MASKED },
    /* the kernel's own network calls (net_info, net_resolve) do not look at a family: the table refuses them */
    { 0x1070, MASKED, ANY, NET }, { 0x1071, MASKED, ANY, NET },
    /* windows, the clipboard, reading settings (what a window needs to look right) */
    { C3_win_create, MASKED, ANY, WINDOWS }, { C3_win_create_ex, MASKED, ANY, WINDOWS },
    { C3_win_close, MASKED, ANY, WINDOWS }, { C3_win_present, MASKED, ANY, WINDOWS },
    { C3_win_wait, MASKED, ANY, WINDOWS }, { C3_win_surface, MASKED, ANY, WINDOWS },
    { C3_win_ctl, MASKED, ANY, WINDOWS }, { C3_win_set_title, MASKED, ANY, WINDOWS },
    { C3_win_set_fullscreen, MASKED, ANY, WINDOWS },
    { C3_win_set_menus, MASKED, ANY, WINDOWS }, { C3_win_fd, MASKED, ANY, WINDOWS },
    { C3_win_take_open, MASKED, ANY, WINDOWS }, { C3_win_set_document, MASKED, ANY, FILES | WINDOWS },
    { C3_clip_set, MASKED, ANY, WINDOWS }, { C3_clip_set_secret, MASKED, ANY, WINDOWS },
    { C3_clip_clear_own, MASKED, ANY, WINDOWS }, { C3_clip_get, MASKED, ANY, WINDOWS },
    { C3_clip_size, MASKED, ANY, WINDOWS }, { C3_clip_has, MASKED, ANY, WINDOWS },
    { C3_setting_get_int, MASKED, ANY, WINDOWS },
    { C3_setting_get_str, MASKED, ANY, WINDOWS }, { C3_setting_changed, MASKED, ANY, WINDOWS },
};

/* What playing a stream needs (audio/dev_dsp.c). Not GETISPACE (recording) and nothing of /dev/mixer. */
static bool playback_request(uint64_t req)
{
    if (req == FIONBIO) return true;
    switch ((uint32_t)req) {
    case SNDCTL_DSP_SPEED: case SNDCTL_DSP_CHANNELS: case SNDCTL_DSP_STEREO: case SNDCTL_DSP_SETFMT:
    case SNDCTL_DSP_GETFMTS: case SNDCTL_DSP_SETFRAGMENT: case SNDCTL_DSP_GETCAPS: case SNDCTL_DSP_POST:
    case SNDCTL_DSP_SETPLAYVOL: case SNDCTL_DSP_GETPLAYVOL: case SNDCTL_DSP_SETTRIGGER:
    case SNDCTL_DSP_GETTRIGGER: case SNDCTL_DSP_RESET: case SNDCTL_DSP_SYNC: case SNDCTL_DSP_GETBLKSIZE:
    case SNDCTL_DSP_GETOSPACE: case SNDCTL_DSP_GETODELAY: case SNDCTL_DSP_GETOPTR: case C3_DSP_GETPOS:
    case C3_DSP_GETOUTPUT:                             /* one word: no device, heard, stalled */
        return true;
    }
    return false;
}

/* C3_win_ctl operations of a player: what has the keyboard focus (2), the window's size and place (5), show part
 * of it (11), hide the pointer while the window is full screen (17), lock the pointer to it (25), and as 11 but
 * ask to be told when it is on the screen (19; docs/graphics/frame-timing.md). None moves, resizes, raises or restyles a
 * window: that stays with the user and the window's frame. */
/* The second buffer of a window it has (docs/graphics/frame-timing.md): add it (20), draw into it (21), swap (22), give it
 * up (23). This function and its one use are all a player needs for it: without them the toolkit draws such a
 * window with one buffer. */
static bool player_buffer_op(uint64_t op) { return op >= 20 && op <= 23; }

static bool player_win_op(uint64_t op)
{
    return op == 2 || op == 5 || op == 11 || op == 17 || op == 19 || op == 25 || player_buffer_op(op);
}

/* Does one column of the table have this call, for a process that lacks the rights in `deny`? */
static bool column_allows(int column, unsigned deny, uint64_t nr, const uint64_t *a)
{
    for (unsigned i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
        if (allowed[i].nr != nr || !(allowed[i].levels & (1u << column)) || (allowed[i].needs & deny)) continue;
        bool ok;
        switch (allowed[i].rule) {
        case NO_EXEC:        ok = !(a[2] & PROT_EXEC); break;
        case IOCTL_PLAIN:    ok = a[1] == FIONBIO || a[1] == TIOCGWINSZ; break;
        case IOCTL_PLAYBACK: ok = playback_request(a[1]); break;
        case WIN_OP:         ok = player_win_op(a[1]); break;
        case NO_ADDRESS:     ok = !a[4]; break;
        default:             ok = true;
        }
        if (ok) return true;            /* a call may have several entries: ioctl */
    }
    return false;
}

bool restrict_allows(int level, unsigned deny, uint64_t nr, const uint64_t *a)
{
    if (level < PROC_UNRESTRICTED || level > PROC_SERVER || (!level && !deny)) return false;
    if (level && !column_allows(level, 0, nr, a)) return false;
    return !deny || column_allows(PROC_UNRESTRICTED, deny, nr, a);
}
