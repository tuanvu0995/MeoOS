/* The table of restricted processes (proc/restrict.c): which system calls each level has, and with which arguments */
#include "restrict.h"
#include "sandbox.h"
#include "confine.h"
#include "share.h"
#include "../../sdk/audio/dsp_core.h"
#include "test.h"

static bool may(int level, uint64_t nr, uint64_t a1, uint64_t a2)
{
    uint64_t a[6] = { 0, a1, a2 };
    return restrict_allows(level, 0, nr, a);
}
#define PLAYER(nr)  may(PROC_PLAYER, nr, 0, 0)
#define COMPUTE(nr) may(PROC_COMPUTE, nr, 0, 0)

static bool masked(unsigned deny, uint64_t nr)
{
    uint64_t a[6] = { 0 };
    return restrict_allows(PROC_UNRESTRICTED, deny, nr, a);
}
#define ALL_MASK (PROC_NO_FILES | PROC_NO_NET | PROC_NO_WINDOWS | PROC_NO_SPAWN)

int main(void)
{
    SECTION("levels");
    CHECK(!may(PROC_UNRESTRICTED, SYS_read, 0, 0));         /* the table is not asked for those */
    CHECK(!may(PROC_SERVER + 1, SYS_read, 0, 0));
    CHECK(PLAYER(SYS_read) && COMPUTE(SYS_read));

    SECTION("a player: allowed");
    const uint16_t yes[] = { SYS_write, SYS_close, SYS_lseek, SYS_pread64, SYS_brk, SYS_munmap, SYS_exit_group, SYS_fcntl,
                             SYS_futex, SYS_clock_gettime, SYS_nanosleep, SYS_getrandom, C3_batch, C3_log,
                             C3_win_present, C3_win_wait, C3_win_surface, C3_win_close, C3_sbx_restrict, SYS_ppoll,
                             C3_win_set_fullscreen };
    for (unsigned i = 0; i < sizeof(yes) / sizeof(yes[0]); i++) CHECK(PLAYER(yes[i]));
    SECTION("a player: the pixels of its window with their scale, as the toolkit asks after a resize");
    CHECK(PLAYER(C3_win_surface_scaled));
    CHECK(!COMPUTE(C3_win_surface_scaled) && !may(PROC_SERVER, C3_win_surface_scaled, 0, 0));
    CHECK(!restrict_allows(PROC_PLAYER, PROC_NO_WINDOWS, C3_win_surface_scaled, (uint64_t[6]){ 0 }));
    SECTION("a player: threads of its own, and nothing that makes a process");
    CHECK(PLAYER(SYS_clone) && PLAYER(SYS_exit) && PLAYER(SYS_futex) && PLAYER(SYS_set_tid_address));
    CHECK(PLAYER(SYS_set_robust_list) && PLAYER(SYS_sched_yield) && PLAYER(SYS_sched_getaffinity));
    CHECK(!PLAYER(221 /* execve */) && !PLAYER(281 /* execveat */) && !PLAYER(435 /* clone3 */));
    CHECK(!COMPUTE(SYS_clone) && !COMPUTE(SYS_set_robust_list) && !COMPUTE(SYS_sched_getaffinity));
    CHECK(!masked(PROC_NO_SPAWN, SYS_clone));
    CHECK(!restrict_allows(PROC_PLAYER, PROC_NO_SPAWN, SYS_clone, (uint64_t[6]){ 0 }));
    CHECK(may(PROC_PLAYER, SYS_mmap, 0, 3) && may(PROC_PLAYER, SYS_mprotect, 0, 1));
    CHECK(may(PROC_PLAYER, C3_win_ctl, 2, 0) && may(PROC_PLAYER, C3_win_ctl, 5, 0) && may(PROC_PLAYER, C3_win_ctl, 11, 0));

    SECTION("a player: refused");
    const uint16_t no[] = { SYS_openat, SYS_newfstatat, SYS_getdents64, SYS_unlinkat, SYS_pipe2, SYS_dup, SYS_dup3,
                            SYS_ftruncate, SYS_pwrite64, SYS_kill, SYS_tkill, SYS_wait4, 198 /* socket */,
                            C3_launch, C3_spawn, C3_app_ctl, C3_win_fd, SYS_eventfd2,
                            C3_getchar, C3_win_create, C3_win_create_ex,
                            C3_win_set_title, C3_win_set_menus, C3_clip_set, C3_clip_get, C3_clip_size, C3_clip_has, C3_notify_post,
                            C3_setting_get_int, C3_setting_set_int, C3_sys_ctl, C3_update, C3_readdir };
    for (unsigned i = 0; i < sizeof(no) / sizeof(no[0]); i++) CHECK(!PLAYER(no[i]));
    CHECK(!may(PROC_PLAYER, SYS_mmap, 0, 5) && !may(PROC_PLAYER, SYS_mprotect, 0, 4));
    for (uint64_t op = 0; op < 4096; op++)
        CHECK(may(PROC_PLAYER, C3_win_ctl, op, 0) == (op == 2 || op == 5 || op == 11 || op == 17 || (op >= 19 && op <= 23) || op == 25));
    /* the whole number counts: nothing that only ends in an allowed one */
    for (int bit = 8; bit < 64; bit++) CHECK(!may(PROC_PLAYER, C3_win_ctl, (1ull << bit) | 19, 0));

    SECTION("a player: ioctl");
    CHECK(may(PROC_PLAYER, SYS_ioctl, 0x5421, 0));          /* FIONBIO */
    CHECK(may(PROC_PLAYER, SYS_ioctl, SNDCTL_DSP_SPEED, 0) && may(PROC_PLAYER, SYS_ioctl, SNDCTL_DSP_SYNC, 0));
    CHECK(may(PROC_PLAYER, SYS_ioctl, C3_DSP_GETPOS, 0) && may(PROC_PLAYER, SYS_ioctl, SNDCTL_DSP_SETTRIGGER, 0));
    CHECK(may(PROC_PLAYER, SYS_ioctl, C3_DSP_GETOUTPUT, 0));              /* whether its sound comes out */
    CHECK(!may(PROC_PLAYER, SYS_ioctl, SNDCTL_DSP_GETISPACE, 0));
    CHECK(!may(PROC_PLAYER, SYS_ioctl, C3_MIXER_READ_OUTPUT, 0));           /* still nothing of the mixer */
    CHECK(!may(PROC_PLAYER, SYS_ioctl, SOUND_MIXER_WRITE_VOLUME, 0));
    CHECK(!may(PROC_PLAYER, SYS_ioctl, 0x5413, 0) && !may(PROC_PLAYER, SYS_ioctl, 0, 0));

    SECTION("a confined file server");
    const uint16_t served[] = { SYS_read, SYS_write, SYS_openat, SYS_newfstatat, SYS_getdents64, C3_readdir, C3_readdir2, SYS_unlinkat,
                                SYS_renameat, SYS_mknodat, SYS_mkdirat, SYS_ppoll, 202 /* accept */, 242, 207, 208, 210, 0x1070,
                                C3_share_ready, C3_share_visit, C3_log, SYS_getrandom };
    for (unsigned i = 0; i < sizeof(served) / sizeof(served[0]); i++) CHECK(may(PROC_SERVER, served[i], 0, 0));
    const uint16_t kept[] = { 198 /* socket */, 200 /* bind */, 201 /* listen */, 203 /* connect */, SYS_ioctl, SYS_kill,
                              SYS_tkill, SYS_tgkill, SYS_wait4, 220 /* clone */, SYS_execve, C3_spawn, C3_launch, SYS_dup,
                              SYS_dup3, SYS_pipe2, SYS_fchmodat, SYS_fchownat, SYS_chdir, SYS_openat2, C3_share_get,
                              C3_share_put, C3_share_config, C3_sbx_confine, C3_sbx_restrict, C3_setting_get_int,
                              C3_win_create, C3_clip_get, C3_sys_ctl, C3_update };
    for (unsigned i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) CHECK(!may(PROC_SERVER, kept[i], 0, 0));
    CHECK(may(PROC_SERVER, SYS_mmap, 0, 3) && !may(PROC_SERVER, SYS_mmap, 0, 5) && !may(PROC_SERVER, SYS_mprotect, 0, 4));
    uint64_t to_address[6] = { 0, 0, 0, 0, 1 }, no_address[6] = { 0 };
    CHECK(restrict_allows(PROC_SERVER, 0, 206, no_address) && !restrict_allows(PROC_SERVER, 0, 206, to_address));

    SECTION("a helper without permissions has what it had");
    CHECK(COMPUTE(SYS_ppoll) && !COMPUTE(C3_win_fd) && !COMPUTE(SYS_eventfd2));
    CHECK(COMPUTE(SYS_dup) && COMPUTE(SYS_ftruncate) && COMPUTE(SYS_pwrite64) && may(PROC_COMPUTE, SYS_ioctl, 0x5413, 0));
    CHECK(!may(PROC_COMPUTE, SYS_ioctl, SNDCTL_DSP_SPEED, 0));
    CHECK(!COMPUTE(C3_win_set_fullscreen) && !COMPUTE(C3_win_present) && !COMPUTE(C3_win_wait) && !COMPUTE(C3_log) && !COMPUTE(C3_sbx_restrict));
    CHECK(!COMPUTE(SYS_openat) && !COMPUTE(C3_spawn));

    SECTION("a rights mask: what every masked process has");
    const uint16_t keep[] = { SYS_read, SYS_write, SYS_mmap, SYS_pipe2, SYS_exit_group, SYS_futex, SYS_wait4, SYS_kill,
                              C3_log, C3_sbx_status, C3_sbx_restrict, C3_drop_gpu,
                              SYS_openat, SYS_newfstatat, SYS_faccessat };   /* user_path() limits these */
    for (unsigned i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) CHECK(masked(ALL_MASK, keep[i]));
    CHECK(may(PROC_UNRESTRICTED, SYS_mmap, 0, 0) == false);                  /* no level, no mask: not asked */

    SECTION("the list of windows and their pictures are for no restricted process");
    CHECK(!masked(0, C3_win_list));
    CHECK(!masked(0, C3_win_list_icon));
    CHECK(!masked(0, C3_win_thumbnail));

    SECTION("a rights mask: each right and its calls");
    const struct { unsigned deny; uint16_t nr; } gone[] = {
        { PROC_NO_FILES, SYS_mknodat }, { PROC_NO_FILES, SYS_mkdirat }, { PROC_NO_FILES, SYS_unlinkat }, { PROC_NO_FILES, SYS_getdents64 },
        { PROC_NO_FILES, SYS_chdir }, { PROC_NO_FILES, C3_trash }, { PROC_NO_FILES, C3_readdir },
        { PROC_NO_FILES, C3_win_set_document }, { PROC_NO_NET, 0x1070 }, { PROC_NO_NET, 0x1071 },
        { PROC_NO_WINDOWS, C3_win_create }, { PROC_NO_WINDOWS, C3_win_set_fullscreen }, { PROC_NO_WINDOWS, C3_clip_get }, { PROC_NO_WINDOWS, C3_clip_has }, { PROC_NO_WINDOWS, C3_setting_get_int },
        { PROC_NO_SPAWN, C3_spawn },
    };
    for (unsigned i = 0; i < sizeof(gone) / sizeof(gone[0]); i++) {
        CHECK(!masked(gone[i].deny, gone[i].nr));
        CHECK(!masked(ALL_MASK, gone[i].nr));
        CHECK(masked(ALL_MASK & ~gone[i].deny, gone[i].nr) || gone[i].nr == C3_win_set_document);
    }

    SECTION("a rights mask: sockets are for the socket layer to decide, by family");
    for (uint16_t nr = 198; nr <= 212; nr++) CHECK(masked(ALL_MASK, nr));
    CHECK(masked(ALL_MASK, 242));

    SECTION("a rights mask: what no masked process has");
    const uint16_t never[] = { C3_launch, C3_show_in_files, C3_notify_post, C3_setting_set_int, C3_sys_ctl, C3_update, C3_getchar,
                               C3_app_ctl };
    for (unsigned i = 0; i < sizeof(never) / sizeof(never[0]); i++) CHECK(!masked(PROC_NO_SPAWN, never[i]));

    SECTION("a level and a mask: both must allow");
    CHECK(!restrict_allows(PROC_COMPUTE, ALL_MASK, SYS_openat, (uint64_t[6]){ 0 }));
    CHECK(!restrict_allows(PROC_PLAYER, PROC_NO_WINDOWS, C3_win_present, (uint64_t[6]){ 0 }));
    CHECK(restrict_allows(PROC_PLAYER, PROC_NO_FILES, C3_win_present, (uint64_t[6]){ 0 }));
    CHECK(restrict_allows(PROC_PLAYER, ALL_MASK, SYS_read, (uint64_t[6]){ 0 }));
    CHECK(!restrict_allows(PROC_PLAYER, ALL_MASK, SYS_mmap, (uint64_t[6]){ 0, 0, 4 }));
    CHECK(restrict_allows(PROC_UNRESTRICTED, ALL_MASK, SYS_mmap, (uint64_t[6]){ 0, 0, 4 }));
    return test_end("restrict_test");
}
