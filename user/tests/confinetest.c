/* confinetest: C3_sbx_confine (docs/security/sandbox-design.md, "The server level") from inside a process. Run by
 * tests/cases/41_sharing.py, as root, on a tree it prepares:
 *
 *   confinetest <dir> <uid>          <dir> below <uid>'s home; in it ro/file, ro/sub/, rw/.secret, rw/keep and
 *                                    out/file, all of <uid>; rw/out is a link to ../out, link a link to ro
 *   confinetest <dir> <uid> once     only confines itself and ends (to see that the kernel gets its memory back)
 *
 * One line per case goes to the system log: a confined process has no terminal any more. */
#include "c3os.h"
#include "c3sys.h"
#include "confine.h"
#include "share.h"

#define AT_FDCWD    (-100)
#define AT_REMOVEDIR 0x200
#define O_RDONLY    0
#define O_WRONLY    1
#define O_CREAT     0100
#define O_DIRECTORY ABI_O_DIRECTORY
#define EPERM_      (-C3_EPERM)
#define EACCES_     (-C3_EACCES)
#define SC6(nr, a, b, c, d, e, f) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

static int bad, count;
static const char *dir;

/* The system log takes 8 lines a second from a confined process: wait, so that none is lost */
static void report(const char *what, bool ok)
{
    count++;
    if (!ok) bad++;
    kprintf("confinetest: %s %s", ok ? "ok  " : "FAIL", what);
    sleep_ms(140);
}

static const char *in(const char *name)
{
    static char path[4][128];
    static int next;
    char *p = path[next++ % 4];
    ksnprintf(p, 128, "%s/%s", dir, name);
    return p;
}

static long open_at(const char *name, int flags) { return SC4(SYS_openat, AT_FDCWD, in(name), flags, 0644); }
static bool opens(const char *name, int flags)
{
    long fd = open_at(name, flags);
    if (fd >= 0) SC1(SYS_close, fd);
    return fd >= 0;
}

static long confine_as(uint16_t uid, uint16_t gid, const char *first, const char *second)
{
    static struct c3_confine c;
    memset(&c, 0, sizeof(c));
    c.uid = uid;
    c.gid = gid;
    c.count = second ? 2 : 1;
    strlcpy(c.root[0].path, first, sizeof(c.root[0].path));
    if (second) {
        strlcpy(c.root[1].path, second, sizeof(c.root[1].path));
        c.root[1].write = 1;
    }
    return SC1(C3_sbx_confine, &c);
}

static long confine(uint16_t uid, const char *first, const char *second)
{
    return confine_as(uid, uid, first, second);
}

/* No name with a leading dot in what either call reads of the folder, and the other names still there */
static bool hides(const char *name)
{
    bool ok = true;
    static struct vdirent entries[16];
    static char raw[2048];
    int seen = 0;
    long fd = open_at(name, O_DIRECTORY), n;
    while ((n = SC3(C3_readdir, fd, entries, 16)) > 0)
        for (long i = 0; i < n; i++, seen++) ok &= entries[i].name[0] != '.';
    ok &= n == 0 && seen > 0;
    SC1(SYS_close, fd);
    seen = 0;
    fd = open_at(name, O_DIRECTORY);
    while ((n = SC3(SYS_getdents64, fd, raw, sizeof(raw))) > 0)
        for (long at = 0; at < n; seen++) {
            const unsigned char *d = (const unsigned char *)raw + at;
            ok &= d[19] != '.';                                 /* struct linux_dirent64: the name */
            at += d[16] | d[17] << 8;                           /* d_reclen */
        }
    ok &= n == 0 && seen > 0;
    SC1(SYS_close, fd);
    return ok;
}

/* Every number restrict.c leaves a server. Anything else must answer EPERM, or ENOSYS where there is no call */
static bool left(long nr)
{
    static const uint16_t list[] = {
        SYS_brk, SYS_mmap, SYS_munmap, SYS_mprotect, SYS_madvise, SYS_exit, SYS_exit_group, C3_set_tls, C3_batch,
        SYS_read, SYS_readv, SYS_pread64, SYS_lseek, SYS_fstat, SYS_write, SYS_writev, SYS_close, SYS_fcntl,
        SYS_ppoll, SYS_pwrite64, SYS_ftruncate, SYS_fsync, SYS_fdatasync, SYS_getpid, SYS_gettid, SYS_getuid,
        SYS_geteuid, SYS_getgid, SYS_getegid, SYS_set_tid_address, SYS_sched_yield, SYS_futex, SYS_umask,
        SYS_rt_sigaction, SYS_rt_sigprocmask, 139, SYS_uname, SYS_nanosleep, SYS_clock_nanosleep,
        SYS_clock_gettime, SYS_gettimeofday, SYS_getrandom, C3_time_format, C3_log, SYS_openat, SYS_newfstatat,
        SYS_getdents64, C3_readdir, C3_readdir2, SYS_mknodat, SYS_mkdirat, SYS_unlinkat, SYS_renameat, SYS_renameat2, SYS_linkat, SYS_statfs, 202, 242,
        207, 206, 208, 210, 0x1070, C3_share_ready, C3_share_visit };
    for (unsigned i = 0; i < sizeof(list) / sizeof(list[0]); i++) if (list[i] == nr) return true;
    return false;
}

static void sweep(void)
{
    int open_numbers = 0;
    for (long nr = 0; nr < C3_BASE + 0x100; nr++) {
        if (nr == 320) nr = C3_BASE;
        if (left(nr)) continue;
        long r = SC6(nr, 0, 0, 0, 0, 0, 0);
        if (r != EPERM_ && r != -C3_ENOSYS) { kprintf("confinetest: FAIL number %d answered %d", (int)nr, (int)r); open_numbers++; }
    }
    report("every other system call number is refused", !open_numbers);
}

int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    dir = argv[1];
    uint16_t uid = (uint16_t)atoi(argv[2]);
    static char ro[128], rw[128], back[64];
    strlcpy(ro, in("ro"), sizeof(ro));
    strlcpy(rw, in("rw"), sizeof(rw));
    if (argc > 3) return confine(uid, ro, rw) ? 1 : 0;

    /* ---- the call itself ---- */
    report("not to root", confine(0, ro, rw) == -C3_EINVAL);
    report("not to group root", confine_as(uid, 0, ro, rw) == -C3_EINVAL);
    bool refused = true;
    static const char *const system_folders[] = { "/etc", "/data", "/dev", "/proc", "/bin", "/tmp", "/var", "/root", "/home" };
    for (unsigned i = 0; i < sizeof(system_folders) / sizeof(system_folders[0]); i++)
        refused &= confine(uid, system_folders[i], NULL) == -C3_EINVAL && confine(uid, ro, system_folders[i]) == -C3_EINVAL;
    report("not a system folder", refused);
    static char home[128];
    strlcpy(home, dir, sizeof(home));
    *strrchr(home, '/') = 0;
    report("not the home itself", confine(uid, home, NULL) == -C3_EINVAL);
    report("no folder in another one", confine(uid, ro, in("ro/sub")) == -C3_EINVAL &&
           confine(uid, in("ro/sub"), ro) == -C3_EINVAL && confine(uid, ro, ro) == -C3_EINVAL);
    report("not the whole file system", confine(uid, "/", NULL) == -C3_EINVAL);
    report("not a relative path", confine(uid, "tmp", NULL) == -C3_EINVAL);
    report("not a path with ..", confine(uid, in("rw/../ro"), NULL) == -C3_EINVAL);
    report("not a link", confine(uid, in("link"), NULL) == -C3_EINVAL);
    report("not a file", confine(uid, in("ro/file"), NULL) == -C3_EINVAL);
    long held = open_at("ro/file", O_RDONLY);
    report("refused while a file is open", held >= 0 && confine(uid, ro, rw) == -C3_EBUSY);
    SC1(SYS_close, held);
    held = open_at("ro", O_DIRECTORY);
    report("refused while a folder is open", held >= 0 && confine(uid, ro, rw) == -C3_EBUSY);
    SC1(SYS_close, held);
    report("a refused call changes nothing", opens("out/file", O_RDONLY) && SC0(SYS_getuid) == 0);
    long sock = SC3(198 /* socket */, 2, 1, 0);

    report("confine", sock >= 0 && confine(uid, ro, rw) == 0);
    report("not a second time", confine(uid, ro, rw) == EPERM_);
    report("the account", SC0(SYS_getuid) == uid && SC0(SYS_geteuid) == uid);
    report("the terminal is closed", SC3(SYS_read, 0, back, 8) == 0 && SC3(SYS_write, 1, "x", 1) == 1);
    sweep();

    /* ---- inside the folders ---- */
    report("a file reads", opens("ro/file", O_RDONLY));
    report("a read-only folder takes no write", open_at("ro/file", O_WRONLY) == EACCES_ &&
           open_at("ro/new", O_WRONLY | O_CREAT) == EACCES_ && SC3(SYS_unlinkat, AT_FDCWD, in("ro/file"), 0) == EACCES_ &&
           SC3(SYS_mkdirat, AT_FDCWD, in("ro/d"), 0755) == EACCES_);
    report("the other one takes them", opens("rw/a", O_WRONLY | O_CREAT) &&
           SC3(SYS_mkdirat, AT_FDCWD, in("rw/d"), 0755) == 0 &&
           SC4(SYS_renameat, AT_FDCWD, in("rw/a"), AT_FDCWD, in("rw/d/a")) == 0 &&
           SC3(SYS_unlinkat, AT_FDCWD, in("rw/d/a"), 0) == 0 && SC3(SYS_unlinkat, AT_FDCWD, in("rw/d"), AT_REMOVEDIR) == 0);
    report("the folder itself stays", SC3(SYS_unlinkat, AT_FDCWD, rw, AT_REMOVEDIR) == EACCES_);

    report("hidden names are not listed", hides("rw"));

    /* ---- and nowhere else ---- */
    report("outside", open_at("out/file", O_RDONLY) == EACCES_ && SC4(SYS_openat, AT_FDCWD, "/etc/passwd", 0, 0) == EACCES_);
    report("look outside", SC4(SYS_newfstatat, AT_FDCWD, in("out/file"), back, 0) == EACCES_);
    report("by ..", open_at("ro/../out/file", O_RDONLY) == EACCES_ && open_at("rw/../../x", O_WRONLY | O_CREAT) < 0);
    report("by a link", !opens("rw/out/file", O_RDONLY) && !opens("rw/out", O_DIRECTORY) && !opens("rw/out/new", O_WRONLY | O_CREAT));
    report("a hidden name", open_at("rw/.hidden", O_WRONLY | O_CREAT) == EACCES_);
    report("what the system says of itself", opens("ro/file", O_RDONLY) && SC4(SYS_openat, AT_FDCWD, "/proc/self/maps", 0, 0) < 0);
    held = open_at("rw/a", O_WRONLY | O_CREAT);
    report("rename stays in its folder", SC4(SYS_renameat, AT_FDCWD, in("rw/a"), AT_FDCWD, in("out/a")) == EACCES_ &&
           SC4(SYS_renameat, AT_FDCWD, in("out/file"), AT_FDCWD, in("rw/b")) == EACCES_ &&
           SC4(SYS_renameat, AT_FDCWD, in("ro/file"), AT_FDCWD, in("rw/b")) == EACCES_);
    SC1(SYS_close, held);
    SC3(SYS_unlinkat, AT_FDCWD, in("rw/a"), 0);
    long folder = open_at("ro", O_DIRECTORY);
    report("from an open folder", folder >= 0 && SC4(SYS_openat, folder, "../out/file", 0, 0) == EACCES_);

    /* ---- refusals by name, one per class ---- */
    long file = open_at("ro/file", O_RDONLY);
    report("no new socket, no connect, no bind", SC3(198, 2, 1, 0) == EPERM_ && SC3(203, sock, back, 16) == EPERM_ &&
           SC3(200, sock, back, 16) == EPERM_);
    report("no datagram to an address", SC6(206, sock, back, 1, 0, back, 16) == EPERM_);
    report("no signal", SC2(SYS_kill, 1, 9) == EPERM_ && SC2(SYS_kill, getpid(), 9) == EPERM_);
    report("no ioctl", SC3(SYS_ioctl, file, 0x5421, back) == EPERM_);
    report("no file mapping", SC6(SYS_mmap, 0, 4096, 1, 0x02, file, 0) == EPERM_);
    report("no executable memory", SC6(SYS_mmap, 0, 4096, 7, 0x22, -1, 0) == EPERM_);
    report("no thread, no program", SC2(SYS_clone, 0, 0) == EPERM_ && SC2(C3_spawn, back, 64) == EPERM_);
    report("no settings, no windows", SC3(C3_setting_get_int, "ui.dark", 0, back) == EPERM_ && SC0(C3_win_fd) == EPERM_);
    char *big = malloc(1 << 20);
    report("memory", big != NULL);
    free(big);

    kprintf("confinetest: %d checks, %d failed", count, bad);
    return bad ? 1 : 0;
}
