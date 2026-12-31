/* TEST PROGRAM (make TESTS=1, tools/proc-test.py): named pipes as programs use them (proc/fifo.c, fs/vfs.c).
 *
 *   fifotest            all checks, one line each, then "fifotest: all passed"
 *   fifotest hold PATH  makes the pipe PATH and keeps it open for 8 seconds (tests/cases/49_files_drives.py)
 */
#include "c3os.h"
#include "c3sys.h"
#include "c3os_syscall.h"

#define SC(nr, a, b, c, d) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
enum { NR_mknodat = 33, NR_unlinkat = 35, NR_openat = 56, NR_close = 57, NR_read = 63, NR_write = 64,
       NR_fchmod = 52, NR_fchown = 55, NR_renameat = 38, NR_ppoll = 73, NR_fstat = 80, NR_utimensat = 88, NR_exit_group = 94, NR_nanosleep = 101, NR_kill = 129, NR_clone = 220,
       NR_wait4 = 260 };
enum { RDONLY = 0, WRONLY = 1, RDWR = 2, NONBLOCK = 04000 };
enum { ENXIO_ = 6, EAGAIN_ = 11, EEXIST_ = 17 };
#define FDCWD   (-100)
#define PIPE    "/tmp/fifotest.pipe"
#define COUNTED 16                      /* proc/proc_test.c: opens of named pipes the VFS counts */
#define MANY    17                      /* the same: a pipe with 65536 ends of each kind */

/* st_mode in struct stat of the architecture's Linux, as 32-bit words */
#ifdef __x86_64__
enum { MODE = 24 / 4 };
#else
enum { MODE = 16 / 4 };
#endif

static int failed;
static void check(const char *what, int ok)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

static void nap(long ms)
{
    int64_t ts[2] = { ms / 1000, (ms % 1000) * 1000000 };
    SC(NR_nanosleep, ts, 0, 0, 0);
}

static int open_(int flags) { return (int)SC(NR_openat, FDCWD, PIPE, flags, 0); }
static long read_(int fd, char *b, long n) { return SC(NR_read, fd, b, n, 0); }
static long write_(int fd, const char *b, long n) { return SC(NR_write, fd, b, n, 0); }
static void close_(int fd) { SC(NR_close, fd, 0, 0, 0); }
static long fork_(void) { return c3_syscall(NR_clone, 17 /* SIGCHLD */, 0, 0, 0, 0, 0); }
static void child_exit(int code) { SC(NR_exit_group, code, 0, 0, 0); for (;;) {} }
static int counted(void) { return (int)c3_syscall(C3_test_object, COUNTED, 0, 0, 0, 0, 0); }

static int wait_for(long pid)
{
    int status = -1;
    return SC(NR_wait4, pid, &status, 0, 0) == pid ? status : -1;
}

/* POLL* bits the descriptor has now */
static int ready(int fd)
{
    struct { int fd; short events, revents; } one = { fd, 1 /* POLLIN */, 0 };
    int64_t none[2] = { 0, 0 };
    c3_syscall(NR_ppoll, (long)&one, 1, (long)none, 0, 8, 0);
    return one.revents;
}

/* How often the task has been woken, of /proc/wakeups; 0: not there */
static long wakeups(long pid)
{
    static char text[16384];
    int fd = vfs_open("/proc/wakeups", 1), got = 0, r;
    while (fd >= 0 && got < (int)sizeof(text) - 1 && (r = vfs_read(fd, text + got, (uint32_t)sizeof(text) - 1 - (uint32_t)got)) > 0)
        got += r;
    vfs_close(fd);
    text[got] = 0;
    const char *s = text;
    while (*s && memcmp(s, "PID WAKEUPS", 11)) s++;
    for (; *s; s++) {
        if (*s != '\n') continue;
        long id = 0, n = 0;
        const char *d = s + 1;
        while (*d >= '0' && *d <= '9') id = id * 10 + *d++ - '0';
        if (id != pid || *d != ' ') continue;
        for (d++; *d >= '0' && *d <= '9'; d++) n = n * 10 + *d - '0';
        return n;
    }
    return 0;
}

/* A child that reads (or writes, into a full pipe) sleeps for a second: how often it was woken meanwhile */
static long woken_while_blocked(int writer)
{
    static char much[65536];
    int p[2];
    if (pipe2(p, 0)) return -1;
    long child = fork_();
    if (child == 0) {
        char c;
        if (writer) write_(p[1], much, sizeof(much)), write_(p[1], "x", 1);
        else read_(p[0], &c, 1);
        child_exit(0);
    }
    nap(200);
    long before = wakeups(child);
    nap(1000);
    long woken = wakeups(child) - before;
    if (writer) read_(p[0], much, sizeof(much));
    else write_(p[1], "x", 1);
    int status = wait_for(child);
    vfs_close(p[0]);
    vfs_close(p[1]);
    return status ? -1 : woken;
}

/* fchmod(), fchown() and futimens() change the file of the pipe, whichever end asks and wherever it is by now */
static void attributes(void)
{
    static const char *other = "/tmp/fifotest.moved";
    int64_t then[4] = { 1000000, 0, 2000000, 0 }, later[4] = { 3000000, 0, 4000000, 0 };
    struct vstat st;
    uint32_t open[40];
    SC(NR_mknodat, FDCWD, PIPE, 0010600, 0);
    int fd = open_(RDONLY | NONBLOCK);
    check("fchmod, fchown and futimens of a named pipe",
          SC(NR_fchmod, fd, 0640, 0, 0) == 0 && SC(NR_fchown, fd, 7, 8, 0) == 0 && SC(NR_utimensat, fd, 0, then, 0) == 0);
    check("change its file", vfs_stat(PIPE, &st) == 0 && st.type == VT_FIFO && st.mode == 0640 && st.uid == 7 && st.gid == 8 &&
          st.mtime == 2000000);
    check("also under its new name", SC(NR_renameat, FDCWD, PIPE, FDCWD, other) == 0 && SC(NR_fchmod, fd, 0604, 0, 0) == 0 &&
          SC(NR_utimensat, fd, 0, later, 0) == 0 && vfs_stat(other, &st) == 0 && st.mode == 0604 && st.mtime == 4000000);
    SC(NR_mknodat, FDCWD, PIPE, 0010600, 0);
    SC(NR_unlinkat, FDCWD, other, 0, 0);
    check("without a name fstat still tells", SC(NR_fchmod, fd, 0444, 0, 0) == 0 && SC(NR_fstat, fd, open, 0, 0) == 0 &&
          (open[MODE] & 07777) == 0444);
    check("and the pipe that has its old name now is another", vfs_stat(PIPE, &st) == 0 && st.mode == 0600);
    close_(fd);
    SC(NR_unlinkat, FDCWD, PIPE, 0, 0);
}

static int hold(const char *path)
{
    if (SC(NR_mknodat, FDCWD, path, 0010600, 0) || SC(NR_openat, FDCWD, path, RDWR, 0) < 0) return 1;
    printf("fifotest: holding\n");
    nap(8000);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "hold")) return hold(argv[2]);
    char b[16] = { 0 };
    uint32_t st[40];
    SC(NR_unlinkat, FDCWD, PIPE, 0, 0);
    check("mkfifo", SC(NR_mknodat, FDCWD, PIPE, 0010600, 0) == 0);
    check("a second one is refused", SC(NR_mknodat, FDCWD, PIPE, 0010600, 0) == -EEXIST_);

    check("a writer that will not wait finds no reader", open_(WRONLY | NONBLOCK) == -ENXIO_);
    int r = open_(RDONLY | NONBLOCK);
    check("a reader that will not wait opens at once", r >= 0);
    check("no writer yet: end of file to read, no hang-up", read_(r, b, 8) == 0 && ready(r) == 0);
    int w = open_(WRONLY | NONBLOCK);
    check("then a writer opens", w >= 0);
    check("nothing written: would block", read_(r, b, 8) == -EAGAIN_);
    check("bytes go through", write_(w, "abc", 3) == 3 && read_(r, b, 8) == 3 && !strcmp(b, "abc"));
    close_(w);
    check("the writer gone: hang-up and end of file", (ready(r) & 0x10 /* POLLHUP */) && read_(r, b, 8) == 0);
    close_(r);

    long child = fork_();
    if (child == 0) {
        int fd = open_(WRONLY);                             /* waits for the reader */
        child_exit(fd >= 0 && write_(fd, "hello", 5) == 5 ? 0 : 1);
    }
    nap(200);
    memset(b, 0, sizeof(b));
    r = open_(RDONLY);
    check("open() of each side waits for the other", r >= 0 && read_(r, b, 8) == 5 && !strcmp(b, "hello"));
    check("the writer ended well, and then the file ends", wait_for(child) == 0 && read_(r, b, 8) == 0);
    close_(r);

    int both = open_(RDWR);
    memset(b, 0, sizeof(b));
    check("for reading and writing it opens at once (make's jobserver)",
          both >= 0 && write_(both, "++", 2) == 2 && read_(both, b, 8) == 2 && b[0] == '+');
    SC(NR_unlinkat, FDCWD, PIPE, 0, 0);
    check("fstat of an open pipe says FIFO, also without its name",
          SC(NR_fstat, both, st, 0, 0) == 0 && (st[MODE] & 0170000) == 0010000);
    close_(both);
    check("nothing is counted after the last close", counted() == 0);

    SC(NR_mknodat, FDCWD, PIPE, 0010600, 0);
    int ok = 1;
    for (int i = 0; i < 20; i++) {
        child = fork_();
        if (child == 0) { open_(i & 1 ? WRONLY : RDONLY); child_exit(1); }
        nap(i % 5 * 10);                                    /* before, while and after it goes to sleep */
        SC(NR_kill, child, 9, 0, 0);
        ok &= wait_for(child) == 9;
    }
    check("a process killed while it waits in open() ends", ok);
    check("and its open is not counted any more", counted() == 0);
    r = open_(RDONLY | NONBLOCK);
    check("nor is it an end of the pipe", r >= 0 && open_(WRONLY | NONBLOCK) >= 0);
    child = fork_();
    if (child == 0) child_exit(write_(open_(WRONLY), "x", 1) == 1 ? 0 : 1);    /* the pipe has its reader */
    check("a child ends with its descriptors", wait_for(child) == 0);
    SC(NR_unlinkat, FDCWD, PIPE, 0, 0);

    attributes();
    check("a pipe counts more than 65535 readers and writers", c3_syscall(C3_test_object, MANY, 0, 0, 0, 0, 0) == 1);

    long reader = woken_while_blocked(0), writer = woken_while_blocked(1);
    printf("  wakeups in a second: reader %ld, writer %ld\n", reader, writer);
    check("who waits for a pipe is not woken until it changes", reader >= 0 && reader <= 1 && writer >= 0 && writer <= 1);

    if (failed) printf("fifotest: %d failed\n", failed);
    else printf("fifotest: all passed\n");
    return failed ? 1 : 0;
}
