/* TEST PROGRAM (user/tests): file locks and paths from a folder descriptor, through the Linux system calls,
 * driven by tools/proc-test.py. Its children are itself.
 *   locktest            all checks
 *   locktest turn [read] only that the file system's lock is handed over in turn (-smp 4 shows it best)
 *   locktest low        that a task of low priority does not keep it while every core is busy; needs
 *                       "locktest lowread" running as a service with "cpu = low" (tools/proc-test.py)
 * Children: "locktest hammer" and "locktest spin" (see in_turn); "locktest peer" does what it is told over its
 * standard input and answers on its standard output. */
#include "c3os.h"
#include "c3sys.h"

enum { NR_newfstatat = 79, NR_statx = 291, NR_fcntl = 25, NR_flock = 32, NR_mkdirat = 34, NR_unlinkat = 35, NR_renameat = 38, NR_openat = 56,
       NR_close = 57, NR_read = 63, NR_write = 64, NR_dup = 23 };
enum { F_GETLK = 5, F_SETLK = 6, F_SETLKW = 7, F_RDLCK = 0, F_WRLCK = 1, F_UNLCK = 2 };
enum { LOCK_SH = 1, LOCK_EX = 2, LOCK_NB = 4, LOCK_UN = 8 };
enum { NR_inotify_init1 = 26, NR_inotify_add_watch = 27, NR_inotify_rm_watch = 28, IN_NONBLOCK_ = 04000 };
enum { ENOENT_ = 2, EAGAIN_ = 11, ENOTDIR_ = 20, EDEADLK_ = 35 };
enum { O_RDONLY_ = 0, O_RDWR_ = 2, O_CREAT_ = 0100, AT_REMOVEDIR_ = 0x200 };

struct flk { int16_t type, whence; int32_t pad; int64_t start, len; int32_t pid, pad2; };

#define SC(nr, a, b, c, d) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

static long at(int dir, const char *path, int flags) { return SC(NR_openat, dir, path, flags, 0644); }
static void cl(long fd) { SC(NR_close, fd, 0, 0, 0); }

static long lock(int fd, int cmd, int type, long start, long len)
{
    struct flk l = { .type = (int16_t)type, .start = start, .len = len };
    return SC(NR_fcntl, fd, cmd, &l, 0);
}

/* ---- the peer: one letter in, its result out ---- */
static int peer(void)
{
    int fd = (int)at(-100, "/tmp/locks", O_RDWR_);
    char c;
    while (SC(NR_read, 0, &c, 1, 0) == 1) {
        long r = 0;
        if (c == 'w') r = lock(fd, F_SETLK, F_WRLCK, 0, 10);
        else if (c == 'W') r = lock(fd, F_SETLKW, F_WRLCK, 0, 10);
        else if (c == 'r') r = lock(fd, F_SETLK, F_RDLCK, 0, 10);
        else if (c == 'u') r = lock(fd, F_SETLK, F_UNLCK, 0, 0);
        else if (c == 'h') r = lock(fd, F_SETLK, F_WRLCK, 100, 1);      /* holds byte 100 */
        else if (c == 'i') r = lock(fd, F_SETLKW, F_WRLCK, 200, 1);     /* then waits for byte 200 */
        else if (c == 'f') r = SC(NR_flock, fd, LOCK_EX | LOCK_NB, 0, 0);
        else if (c == 's') r = SC(NR_flock, fd, LOCK_SH, 0, 0);
        else if (c == 'x') r = SC(NR_flock, fd, LOCK_EX, 0, 0);          /* waits */
        else if (c == 'n') r = SC(NR_flock, fd, LOCK_UN, 0, 0);
        SC(NR_write, 1, &r, sizeof(r), 0);
    }
    return 0;
}

static int to_peer, from_peer;
static void tell(char c) { SC(NR_write, to_peer, &c, 1, 0); }
static long answer(void)
{
    long r = -1000;
    SC(NR_read, from_peer, &r, sizeof(r), 0);
    return r;
}
static long ask(char c) { tell(c); return answer(); }

static int start_peer(void)
{
    int in[2], out[2];
    pipe2(in, 0);
    pipe2(out, 0);
    const char *argv[] = { "locktest", "peer", NULL };
    struct c3_spawn_fd fds[2] = { { in[0], 0 }, { out[1], 1 } };
    struct c3_spawn req = { .program = "locktest", .argv = argv, .fds = fds, .fd_count = 2 };
    int pid = c3_spawn(&req);
    vfs_close(in[0]);
    vfs_close(out[1]);
    to_peer = in[1];
    from_peer = out[0];
    return pid;
}

static void record_locks(void)
{
    int fd = (int)at(-100, "/tmp/locks", O_RDWR_ | O_CREAT_);
    int pid = start_peer(), status = 0;
    CHECK("a write lock", fd >= 0 && lock(fd, F_SETLK, F_WRLCK, 0, 10) == 0);
    CHECK("another process is refused", ask('w') == -EAGAIN_ && ask('r') == -EAGAIN_);
    lock(fd, F_SETLK, F_UNLCK, 3, 4);
    CHECK("the middle given back leaves both ends", ask('r') == -EAGAIN_);
    CHECK("made a read lock, it is shared", lock(fd, F_SETLK, F_RDLCK, 0, 10) == 0 && ask('r') == 0 && ask('w') == -EAGAIN_);
    ask('u');
    struct flk l = { .type = F_WRLCK, .start = 0, .len = 0 };
    ask('h');
    CHECK("F_GETLK tells who", SC(NR_fcntl, fd, F_GETLK, &l, 0) == 0 && l.type == F_WRLCK && l.start == 100 && l.len == 1 &&
          l.pid == pid);
    ask('u');
    lock(fd, F_SETLK, F_WRLCK, 0, 10);
    int other = (int)at(-100, "/tmp/locks", O_RDONLY_);
    cl(other);
    CHECK("closing ANY descriptor of the file drops the process's locks", ask('w') == 0);
    ask('u');

    lock(fd, F_SETLK, F_WRLCK, 0, 10);
    tell('W');
    lock(fd, F_SETLK, F_UNLCK, 0, 10);
    CHECK("F_SETLKW is woken when the lock is given back", answer() == 0);
    ask('u');

    lock(fd, F_SETLK, F_WRLCK, 200, 1);
    ask('h');
    tell('i');                                      /* the peer holds 100 and waits for 200 */
    { int64_t ts[2] = { 0, 200000000 }; SC(101, ts, 0, 0, 0); }
    CHECK("a ring of waiters is refused", lock(fd, F_SETLKW, F_WRLCK, 100, 1) == -EDEADLK_);
    lock(fd, F_SETLK, F_UNLCK, 0, 0);
    CHECK("and the other goes on", answer() == 0);

    SC(NR_flock, fd, LOCK_SH, 0, 0);
    ask('s');
    tell('x');                                      /* gives its shared lock up and waits for ours */
    { int64_t ts[2] = { 0, 200000000 }; SC(101, ts, 0, 0, 0); }
    CHECK("two holders of a shared flock can both ask for the exclusive one",
          SC(NR_flock, fd, LOCK_EX | LOCK_NB, 0, 0) == 0);
    SC(NR_flock, fd, LOCK_UN, 0, 0);
    CHECK("and the one that waits gets it next", answer() == 0);
    ask('n');

    CHECK("flock", SC(NR_flock, fd, LOCK_EX, 0, 0) == 0 && ask('f') == -EAGAIN_);
    CHECK("record locks do not see it", ask('w') == 0);
    ask('u');
    int twin = (int)SC(NR_dup, fd, 0, 0, 0);
    cl(fd);
    CHECK("it stays while a duplicate is open", ask('f') == -EAGAIN_);
    cl(twin);
    CHECK("and goes with the last descriptor", ask('f') == 0);
    vfs_close(to_peer);
    vfs_close(from_peer);
    waitpid(pid, &status, 0);
    vfs_remove("/tmp/locks");
}

static void folder_paths(void)
{
    char c = 0;
    SC(NR_mkdirat, -100, "/tmp/d", 0755, 0);
    long dir = at(-100, "/tmp/d", O_RDONLY_);
    long f = at((int)dir, "f", O_RDWR_ | O_CREAT_);
    CHECK("openat from a folder descriptor", dir >= 0 && f >= 0);
    SC(NR_write, f, "x", 1, 0);
    cl(f);
    /* these answer into user memory: the kernel logs a BUG line, which proc-test looks for, if it still holds
     * the lock that keeps names still */
    static uint8_t st[256];
    CHECK("fstatat and statx from a folder descriptor",
          SC(NR_newfstatat, dir, "f", st, 0) == 0 && c3_syscall(NR_statx, dir, (long)"f", 0, 0x7ff, (long)st, 0) == 0);
    CHECK("mkdirat and .. from it", SC(NR_mkdirat, dir, "sub", 0755, 0) == 0 &&
          (f = at((int)dir, "sub/../f", O_RDONLY_)) >= 0 && SC(NR_read, f, &c, 1, 0) == 1 && c == 'x');
    cl(f);
    f = at((int)dir, "f", O_RDONLY_);
    CHECK("a file descriptor is not a folder", at((int)f, "x", O_RDONLY_) == -ENOTDIR_);
    cl(f);
    SC(NR_renameat, -100, "/tmp/d", -100, "/tmp/e");
    SC(NR_mkdirat, -100, "/tmp/d", 0755, 0);        /* another folder takes the old name */
    f = at((int)dir, "f", O_RDONLY_);
    CHECK("the descriptor follows its folder when it is renamed", f >= 0);
    cl(f);
    SC(NR_unlinkat, dir, "sub", AT_REMOVEDIR_, 0);
    SC(NR_unlinkat, dir, "f", 0, 0);
    SC(NR_unlinkat, -100, "/tmp/e", AT_REMOVEDIR_, 0);
    SC(NR_mkdirat, -100, "/tmp/e", 0755, 0);
    CHECK("once removed it names nothing, not what took its place", at((int)dir, "f", O_RDWR_ | O_CREAT_) == -ENOENT_);
    cl(dir);
    vfs_remove("/tmp/e");
    vfs_remove("/tmp/d");
}

struct ievent { int32_t wd; uint32_t mask, cookie, len; char name[16]; };

/* The next event: its mask (0: none waits), and whether its name is `name` */
static char events[512];
static long have, used;
static uint32_t next_event(int in, const char *name, uint32_t *cookie)
{
    if (used >= have) {
        have = SC(NR_read, in, events, sizeof(events), 0);
        used = 0;
        if (have <= 0) { have = 0; return 0; }
    }
    struct ievent *e = (struct ievent *)(events + used);
    used += 16 + e->len;
    if (cookie) *cookie = e->cookie;
    if (name ? !e->len || strcmp(e->name, name) : e->len != 0) return 0xffffffffu;
    return e->mask;
}

/* A buffer that starts 8 bytes before a page ends: less than one event fits in the first page */
static void across_pages(int in)
{
    static char two[2 * 4096] __attribute__((aligned(4096)));
    char *b = two + 4096 - 8;
    cl(at(-100, "/tmp/w/page", O_RDWR_ | O_CREAT_));
    long n = SC(NR_read, in, b, 256, 0);
    struct ievent *e = (struct ievent *)b;
    CHECK("events into a buffer across two pages", n >= 32 && e->mask == 0x100 && !strcmp(e->name, "page"));
    SC(NR_unlinkat, -100, "/tmp/w/page", 0, 0);
    while (SC(NR_read, in, two, sizeof(two), 0) > 0) ;
}

static void watching(void)
{
    uint32_t c1 = 0, c2 = 0;
    SC(NR_mkdirat, -100, "/tmp/w", 0755, 0);
    int in = (int)SC(NR_inotify_init1, IN_NONBLOCK_, 0, 0, 0);
    int wd = (int)SC(NR_inotify_add_watch, in, "/tmp/w", 0xfff, 0);
    CHECK("a watch on a folder", in >= 0 && wd > 0 && next_event(in, NULL, 0) == 0);
    across_pages(in);
    long f = at(-100, "/tmp/w/a", O_RDWR_ | O_CREAT_);
    SC(NR_write, f, "x", 1, 0);
    cl(f);
    CHECK("create, modify, close after writing", next_event(in, "a", 0) == 0x100 && next_event(in, "a", 0) == 0x2 &&
          next_event(in, "a", 0) == 0x8);
    SC(NR_renameat, -100, "/tmp/w/a", -100, "/tmp/w/b");
    CHECK("a rename is two events that belong together", next_event(in, "a", &c1) == 0x40 && next_event(in, "b", &c2) == 0x80 &&
          c1 && c1 == c2);
    SC(NR_unlinkat, -100, "/tmp/w/b", 0, 0);
    SC(NR_mkdirat, -100, "/tmp/w/s", 0755, 0);
    CHECK("delete, and a folder says it is one", next_event(in, "b", 0) == 0x200 && next_event(in, "s", 0) == (0x100 | 0x40000000u));
    SC(NR_unlinkat, -100, "/tmp/w/s", AT_REMOVEDIR_, 0);
    next_event(in, "s", 0);
    for (int i = 0; i < 300; i++) {
        f = at(-100, "/tmp/w/many", O_RDWR_ | O_CREAT_);
        cl(f);
        SC(NR_unlinkat, -100, "/tmp/w/many", 0, 0);
    }
    uint32_t last = 0, m;
    have = used = 0;
    while ((m = next_event(in, "many", 0))) if (m != 0) last = m;
    CHECK("a queue that fills says it overflowed, and no file operation failed", last == 0xffffffffu || last == 0x4000);
    SC(NR_unlinkat, -100, "/tmp/w", AT_REMOVEDIR_, 0);
    have = used = 0;
    CHECK("the watched folder removed: itself, then ignored", next_event(in, NULL, 0) == 0x400 && next_event(in, NULL, 0) == 0x8000);
    CHECK("its watch is gone", SC(NR_inotify_rm_watch, in, wd, 0, 0) != 0);
    CHECK("a device is not watched", SC(NR_inotify_add_watch, in, "/dev/null", 0xfff, 0) == -22);
    cl(in);
}

/* ---- the file system's lock is handed over in turn (fs/vfs.c) ----
 * "locktest hammer" writes a block and syncs it in a loop for HAMMER_MS: each sync holds the lock while the disk
 * works, and next to nothing lies between one and the next. Meanwhile this process reads a small file again and
 * again. On one core the two take turns anyway: it takes several to show a waiter being passed over.
 * "locktest turn read" has the loop read a cached 128 KB instead, to see what taking turns costs: the lock is then
 * held briefly, and taking turns shows its cost.
 *
 * "locktest low" adds a reader of low priority ("locktest lowread", a service) and SPINNERS processes that keep
 * every core busy but for SPIN_IDLE_MS of each SPIN_PERIOD_MS. In the gap the low reader runs, and when the gap is
 * over it often waits for the lock or holds it; if it then got no core, the lock would stay taken until the next
 * gap, which is longer than WAIT_MOST_MS. */
enum { NR_lseek = 62, NR_fsync = 82, NR_clock_gettime = 113, HAMMER_MS = 3000, WAIT_MOST_MS = 200, ROUNDS_LEAST = 1000 };
enum { SPINNERS = 8, SPIN_PERIOD_MS = 500, SPIN_IDLE_MS = 50, SPIN_MS = HAMMER_MS + 500, LOW_MS = 15000 };

static long ms_now(void)
{
    int64_t ts[2];
    SC(NR_clock_gettime, 1, ts, 0, 0);
    return (long)(ts[0] * 1000000 + ts[1] / 1000);              /* microseconds */
}

static int hammer(bool reads)
{
    static char block[128 << 10];
    int fd = (int)at(-100, "/tmp/hammer", O_RDWR_ | O_CREAT_);
    long rounds = 0, end = ms_now() + HAMMER_MS * 1000L;
    for (; fd >= 0 && ms_now() < end; rounds++) {
        block[0] = (char)rounds;
        SC(NR_lseek, fd, 0, 0, 0);
        if (reads && rounds) {
            if (SC(NR_read, fd, block, sizeof(block), 0) != sizeof(block)) return 1;
        } else if (SC(NR_write, fd, block, reads ? sizeof(block) : 4096, 0) <= 0 || SC(NR_fsync, fd, 0, 0, 0)) {
            return 1;
        }
    }
    printf("locktest: the loop %s %ld times in %d ms\n", reads ? "read" : "synced", rounds, HAMMER_MS);
    cl(fd);
    return fd < 0;
}

static int spin(void)
{
    long end = ms_now() + SPIN_MS * 1000L;
    for (long now; (now = ms_now()) < end; ) {
        long into = now / 1000 % SPIN_PERIOD_MS;            /* by the clock: all spinners pause at once */
        if (into >= SPIN_PERIOD_MS - SPIN_IDLE_MS) sleep_ms((uint32_t)(SPIN_PERIOD_MS - into));
    }
    return 0;
}

static char read_small(void)
{
    char c = 0;
    int fd = (int)at(-100, "/tmp/small", O_RDONLY_);
    SC(NR_read, fd, &c, 1, 0);
    cl(fd);
    return c;
}

/* The reader of low priority. It reads until its time is over, whether or not the file is there yet: opening
 * takes the lock either way. */
static int lowread(void)
{
    long found = 0, end = ms_now() + LOW_MS * 1000L;
    while (ms_now() < end) found += read_small() == 'x';
    printf("locktest: the low reader read %ld times\n", found);
    return 0;
}

static void in_turn(bool reads, bool low)
{
    int fd = (int)at(-100, "/tmp/small", O_RDWR_ | O_CREAT_);
    CHECK("a small file", SC(NR_write, fd, "x", 1, 0) == 1);
    cl(fd);

    const char *argv[] = { "locktest", "hammer", reads ? "read" : NULL, NULL };
    struct c3_spawn_fd out = { 1, 1 };
    struct c3_spawn req = { .program = "locktest", .argv = argv, .fds = &out, .fd_count = 1 };
    const char *spin_argv[] = { "locktest", "spin", NULL };
    struct c3_spawn spin_req = { .program = "locktest", .argv = spin_argv, .fds = &out, .fd_count = 1 };
    int spinners[SPINNERS], status = -1;
    for (int i = 0; low && i < SPINNERS; i++) spinners[i] = c3_spawn(&spin_req);
    int pid = c3_spawn(&req);
    long longest = 0, rounds = 0, end = ms_now() + HAMMER_MS * 1000L;
    for (long before = ms_now(), now; before < end; before = now, rounds++) {
        char c = read_small();
        now = ms_now();
        if (c != 'x') break;
        if (now - before > longest) longest = now - before;
    }
    waitpid(pid, &status, 0);
    for (int i = 0; low && i < SPINNERS; i++) waitpid(spinners[i], NULL, 0);
    printf("locktest: beside a loop that %s, %ld small reads, the longest took %ld us\n", reads ? "reads" : "syncs",
           rounds, longest);
    CHECK(low ? "a task of low priority does not keep the lock while every core is busy"
              : "a task that locks in a loop does not keep the others waiting",
          status == 0 && rounds > ROUNDS_LEAST && longest < WAIT_MOST_MS * 1000L);
    vfs_remove("/tmp/hammer");
    vfs_remove("/tmp/small");
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "peer")) return peer();
    if (argc > 1 && !strcmp(argv[1], "hammer")) return hammer(argc > 2);
    if (argc > 1 && !strcmp(argv[1], "spin")) return spin();
    if (argc > 1 && !strcmp(argv[1], "lowread")) return lowread();
    if (argc > 1 && !strcmp(argv[1], "turn")) { in_turn(argc > 2, false); return bad; }
    if (argc > 1 && !strcmp(argv[1], "low")) { in_turn(false, true); return bad; }
    record_locks();
    folder_paths();
    watching();
    in_turn(false, false);
    printf(bad ? "locktest: %d failed\n" : "locktest: all passed\n", bad);
    return bad;
}
