/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app; apps are Rust.
 *
 * The smallest MeoOS program in C: runs as a process of its own. Also a self-test of the system call layer:
 *   chello             greeting
 *   chello test         files, memory, time, arguments
 *   chello crash        writes to address 0: only this process ends
 *   chello kernel       tries to read kernel memory: only this process ends
 *   chello hog          allocates memory until it is refused
 *   chello fill <MB> [file]   writes a pattern to that much memory and reads it back; with a file name it
 *                       holds the memory until that file exists (several at once fill all of RAM)
 *   chello exit <n>     ends with that exit code;   chello sleep <ms>   sleeps, then ends
 *   chello linger <ms>  prints one line after 2 s, when its start is long over, then sleeps: a quiet service
 *   chello env <NAME>   prints the variable, the working directory and the user id
 *   chello window <ms>  opens a window, sleeps, closes it and sleeps again as long
 *   chello args ...     prints how many arguments arrived
 *   chello fdmode       as an ordinary user: a descriptor gives no more than the open asked for and was
 *                       allowed (/tmp/fdmode-root is a file of root's that everybody may read)
 *   chello hang|block   opens a window and never reads its events: busy in a loop, or asleep in a system call
 *   chello endtask <pid>   ends a task by its pid and serial, as Task Manager does; a wrong serial first
 *   chello noperm       for a child without permissions: tries each kind of call that must be refused
 *   chello fd <n>       exit 0 when descriptor n is open, 1 when it is not
 *   chello rofd <n>     exit 0 when descriptor n, a file given read-only, cannot be written or truncated
 *   chello blast <bytes>   writes that many bytes to standard output as fast as it can (spawntest bench)
 *   chello filter       copies standard input to standard output and nothing else
 *   chello killcheck <own> <other>   as an ordinary user: may end its own process, not another user's task
 *                       and not an essential one
 *   chello tls          prints the thread pointer it started with, then sets one of its own
 *   chello muted [app]  the mute state of its own notifications, or of a program of the system
 *   chello settings     counts the settings keys it may see
 *   chello gen <file|-> <bytes>   writes that many pseudo-random bytes (every value, 0x00 and 0x03 included)
 *                       to the file or to standard output, and prints their checksum on the kernel log
 *   chello sum          reads standard input to its end and prints the byte count and checksum
 *   chello churn <file> rewrites, extends and syncs the file for ever (to be killed in the middle)
 *   chello spew         writes lines for ever (ends when the reader of its pipe has gone)
 *   chello stain <MB>   fills memory with a marker and ends;   chello clean <MB>   looks for the marker in
 *                       fresh memory (pages of a process that ended must not show up in another)
 *   chello gui [n]      opens and closes a window n times
 *   chello bench        time of a system call
 *   chello spin <ms>    counts in a loop for that long and prints how far it got (work done per time)
 *   chello smp <n> [seconds]   for several cores: FP registers and fresh mappings must survive every move
 *                       of the process to another core; run two or more at once with different n */
#include "c3os.h"
#include "c3sys.h"
#include "keyapp.h"
#include "win.h"
#include "settings.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */


/* Sleeping and computing in turns moves the process between the cores. Two things must hold wherever it
 * continues: its FP registers are its own (not those of a process that ran there meanwhile), and a page it
 * has just mapped is that page (not one it unmapped earlier, which a stale TLB entry of the core it is
 * resumed on would still show). */
static int smp_check(uint64_t n, uint32_t seconds)
{
    uint32_t end = millis() + seconds * 1000, rounds = 0, bad_fp = 0, bad_map = 0;
    while ((int32_t)(end - millis()) > 0) {
        uint64_t tag = (n << 32) | ++rounds;
        fp_put(tag);
        volatile uint64_t *m = (volatile uint64_t *)SC5(SYS_mmap, 0, 4096, 3, 0x22, -1);
        if ((long)m <= 0) { printf("smp %u: mmap failed\n", (unsigned)n); return 1; }
        if (m[0] != 0) bad_map++;                           /* a fresh page reads as zero */
        m[0] = tag;
        if (rounds % 3 == 0) sleep_ms(1);                   /* wake up on whichever core takes us */
        else for (volatile int i = 0; i < 20000; i++) { }   /* or get preempted and moved */
        if (m[0] != tag) bad_map++;
        if (fp_low() != tag || fp_high() != tag) bad_fp++;
        SC2(SYS_munmap, m, 4096);
    }
    printf("smp %u: %u rounds, %u wrong FP registers, %u wrong pages: %s\n", (unsigned)n, (unsigned)rounds,
           (unsigned)bad_fp, (unsigned)bad_map, bad_fp || bad_map ? "FAIL" : "ok");
    return bad_fp || bad_map ? 1 : 0;
}

/* FNV-1a over a stream, and the byte generator of "gen" */
static uint64_t fnv(uint64_t h, const uint8_t *p, long n) { while (n--) h = (h ^ *p++) * 0x100000001b3ull; return h; }
#define FNV_START 0xcbf29ce484222325ull
#define STAIN     0x5ec2e75a5ec2e75aull

/* PRIVATE_KB and RSS_KB of this process, found in /proc/procs by its pid (columns 1, 6 and 7) */
static void own_memory(long *private_kb, long *rss_kb)
{
    static char list[8192];
    *private_kb = *rss_kb = -1;
    int fd = vfs_open("/proc/procs", VO_READ), n = fd < 0 ? 0 : vfs_read(fd, list, sizeof(list) - 1);
    if (fd >= 0) vfs_close(fd);
    list[n > 0 ? n : 0] = 0;
    for (const char *line = list; line; line = strstr(line, "\n")) {
        if (*line == '\n') line++;
        if (atoi(line) != getpid()) continue;
        const char *col = line;
        for (int i = 1; i <= 6 && col; i++) {
            col = strstr(col, " ");
            if (col) col++;
            if (i == 5 && col) *rss_kb = atoi(col);
            if (i == 6 && col) *private_kb = atoi(col);
        }
        return;
    }
}

static int more_tests(int argc, char **argv)
{
    static uint8_t buf[4096];
    if (argc > 2 && !strcmp(argv[1], "exit")) return atoi(argv[2]);
    if (argc > 2 && !strcmp(argv[1], "linger")) { sleep_ms(2000); printf("lingering\n"); sleep_ms((uint32_t)atoi(argv[2])); return 0; }
    if (argc > 2 && !strcmp(argv[1], "sleep")) { sleep_ms((uint32_t)atoi(argv[2])); return 0; }
    if (argc > 1 && !strcmp(argv[1], "cache")) {          /* XDG_CACHE_HOME is this program's own, whoever started it */
        const char *data = getenv("C3_APPDATA"), *cache = getenv("XDG_CACHE_HOME");
        size_t n = data ? strlen(data) : 0;
        return !(data && cache && !strncmp(cache, data, n) && !strcmp(cache + n, "/cache"));
    }
    if (argc > 2 && !strcmp(argv[1], "env")) {
        char cwd[128] = "?";
        SC2(SYS_getcwd, cwd, sizeof(cwd));
        const char *v = getenv(argv[2]);
        printf("%s=%s cwd=%s uid=%d\n", argv[2], v ? v : "(unset)", cwd, (int)SC0(SYS_getuid));
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "muted")) {            /* its own (no name), or of a program of the system */
        printf("muted: %ld\n", SC3(C3_notify_ctl, C3_NOTIFY_MUTED, argc > 2 ? argv[2] : "", 1));
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "badtls")) {
        /* a thread pointer above user space, the first of them not even canonical on x86-64: refused, both ways */
        static __attribute__((aligned(16))) char stack[4096];
        const long bad[] = { (long)0x0000800000000000ul, (long)0xffffffff80000000ul };
        for (int i = 0; i < 2; i++) {
            long set = SC1(C3_set_tls, bad[i]);
            /* CLONE_VM, FS, FILES, SIGHAND, THREAD, SETTLS; the pointer in the place of both ABIs */
            long made = c3_syscall(SYS_clone, 0x90f00, (long)(stack + sizeof(stack)), 0, bad[i], bad[i], 0);
            printf("badtls %d: set=%ld clone=%ld\n", i, set, made);
        }
        return 0;
    }
#ifdef __aarch64__
    if (argc > 1 && !strcmp(argv[1], "tls")) {
        uint64_t tp;
        __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
        printf("tls at start: %lu\n", (unsigned long)tp);
        SC1(C3_set_tls, 0x5a5a5a5a);
        return 0;
    }
#endif
    if (argc > 1 && (!strcmp(argv[1], "hang") || !strcmp(argv[1], "block"))) {
        if (win_create("Not responding", 260, 120) < 0) return 1;
        if (argv[1][0] == 'b') for (;;) sleep_ms(60000);
        for (;;) __asm__ volatile("");              /* computes for ever */
    }
    if (argc > 2 && !strcmp(argv[1], "endtask")) {
        static char list[8192];
        int n = file_read("/proc/tasks", list, sizeof(list) - 1), pid = atoi(argv[2]);
        uint32_t serial = 0;
        list[n > 0 ? n : 0] = 0;
        for (char *line = list; line && *line; ) {
            char *end = strchr(line, '\n'), *field = line;
            if (end) *end = 0;
            for (int i = 0; field && i < 8; i++) field = strchr(field, ' '), field = field ? field + 1 : NULL;
            if (field && atoi(line) == pid) serial = (uint32_t)atoi(field);   /* SERIAL, the ninth column */
            line = end ? end + 1 : NULL;
        }
        int stale = task_kill_serial(pid, serial + 1000), own = task_kill_serial(pid, serial);
        printf("endtask: serial known %d, wrong serial %d, right serial %d\n", serial != 0, stale, own);
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "fd")) return SC3(SYS_fcntl, atoi(argv[2]), 1, 0) < 0;   /* F_GETFD */
    if (argc > 2 && !strcmp(argv[1], "rofd")) {
        int fd = atoi(argv[2]);
        return !(vfs_write(fd, "x", 1) == -C3_EBADF && SC2(SYS_ftruncate, fd, 0) == -C3_EBADF && vfs_read(fd, buf, 16) == 9);
    }
    if (argc > 2 && !strcmp(argv[1], "blast")) {
        for (long left = atoi(argv[2]), w; left > 0; left -= w)
            if ((w = vfs_write(1, buf, (uint32_t)(left < (long)sizeof(buf) ? left : (long)sizeof(buf)))) <= 0) return 1;
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "filter")) {
        int n;
        while ((n = vfs_read(0, buf, sizeof(buf))) > 0)
            for (int done = 0, w; done < n; done += w)
                if ((w = vfs_write(1, buf + done, (uint32_t)(n - done))) <= 0) return 1;
        return n < 0;
    }
    if (argc > 1 && !strcmp(argv[1], "noperm")) {          /* answers go to fd 1, the one thing it was given */
        int fds[2], status, open = 0;
        struct vstat st;
        struct c3_spawn req = { 0 };
#define REFUSED(what, call) do { long r = (long)(call); if (r != -C3_EPERM) { printf("noperm: %s gave %ld\n", what, r); open++; } } while (0)
        REFUSED("open", SC4(SYS_openat, -100, "/etc/passwd", 0, 0));
        REFUSED("stat", vfs_stat("/etc", &st));
        REFUSED("mkdir", vfs_mkdir("/tmp/noperm"));
        REFUSED("remove", vfs_remove("/tmp/noperm"));
        REFUSED("chdir", vfs_chdir("/"));
        REFUSED("socket", SC3(198, 2, 1, 0));
        REFUSED("window", SC4(C3_win_create, "x", 100, 100, 0));
        REFUSED("clipboard", SC2(C3_clip_set, "x", 1));
        REFUSED("setting", SC3(C3_setting_get_int, "ui.dark", 0, 0));
        REFUSED("launch", SC1(C3_launch, "hellogui"));
        REFUSED("spawn", c3_spawn(&req));
        REFUSED("pipe", pipe2(fds, 0));
        REFUSED("wait", waitpid(-1, &status, C3_WNOHANG));
        REFUSED("kill", proc_kill(1));
        REFUSED("system", SC3(C3_sys_ctl, 0, 0, 0));
        REFUSED("log", SC2(C3_log, "x", 1));
        REFUSED("time format", SC4(C3_time_format, buf, 32, 0, 0));
        REFUSED("executable mapping", SC5(SYS_mmap, 0, 4096, 5, 0x22, -1));
        void *page = (void *)SC5(SYS_mmap, 0, 4096, 3, 0x22, -1);
        REFUSED("making memory executable", SC3(SYS_mprotect, page, 4096, 5));
        REFUSED("device control", SC3(SYS_ioctl, 1, 0x5401, buf));
        struct c3_call batch = { .nr = C3_launch };
        c3_batch(&batch, 1);
        REFUSED("launch in a batch", batch.result);
#undef REFUSED
        printf("noperm: %d calls were not refused; data folder %s\n", open, getenv("C3_APPDATA") ? "set" : "none");
        return open != 0;
    }
    if (argc > 2 && !strcmp(argv[1], "window")) {
        int w = win_create("Held window", 260, 120);
        if (w < 0) return 1;
        sleep_ms((uint32_t)atoi(argv[2]));
        win_close(w);
        sleep_ms((uint32_t)atoi(argv[2]));
        return 0;
    }
    if (argc > 3 && !strcmp(argv[1], "killcheck")) {
        int own = proc_kill(atoi(argv[2])), other = proc_kill(atoi(argv[3])), needed = proc_kill(1);
        printf("killcheck: uid %d own %d other %d essential %d\n", (int)SC0(SYS_getuid), own, other, needed);
        return !(own == 0 && other == -C3_EPERM && needed == -C3_EBUSY);
    }
    if (argc > 1 && !strcmp(argv[1], "args")) { printf("%d arguments\n", argc - 2); return 0; }
    if (argc > 3 && !strcmp(argv[1], "inode")) {            /* what a folder and stat say of one entry of it */
        static uint8_t ent[2048];
        uint64_t st[16], listed = 0, type = 0;
        char path[128];
        snprintf(path, sizeof(path), "%s/%s", argv[2], argv[3]);
        long fd = SC4(SYS_openat, -100, argv[2], 0, 0), n;
        while (fd >= 0 && (n = SC3(SYS_getdents64, fd, ent, sizeof(ent))) > 0)
            for (long at = 0; at < n; at += ent[at + 16] | ent[at + 17] << 8)
                if (!strcmp((const char *)ent + at + 19, argv[3])) { memcpy(&listed, ent + at, 8); type = ent[at + 18]; }
        if (SC4(SYS_newfstatat, -100, path, st, 0x100)) return 1;
        printf("d_ino %u st_ino %u d_type %u\n", (unsigned)listed, (unsigned)st[1], (unsigned)type);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "settings")) {
        char key[64];
        int n = 0, ui = 0;
        while (settings_list(n, key, sizeof(key)) == 0) { ui += !strncmp(key, "ui.", 3); n++; }
        printf("%d settings keys, %d of them ui.*\n", n, ui);
        return 0;
    }
    if (argc > 3 && !strcmp(argv[1], "gen")) {
        long left = atoi(argv[3]), total = left;
        int fd = strcmp(argv[2], "-") ? vfs_open(argv[2], VO_WRITE | VO_CREAT | VO_TRUNC) : 1;
        uint64_t h = FNV_START;
        uint32_t x = 12345;
        if (fd < 0) { printf("gen: cannot create %s\n", argv[2]); return 1; }
        while (left > 0) {
            long n = left < (long)sizeof(buf) ? left : (long)sizeof(buf);
            for (long i = 0; i < n; i++) { x = x * 1664525u + 1013904223u; buf[i] = (uint8_t)(x >> 24); }
            if (vfs_write(fd, buf, (uint32_t)n) != n) { kprintf("gen: short write"); return 1; }
            h = fnv(h, buf, n);
            left -= n;
        }
        if (fd != 1) vfs_close(fd);
        kprintf("gen: %ld bytes, checksum %08x%08x", total, (unsigned)(h >> 32), (unsigned)h);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "sum")) {
        uint64_t h = FNV_START;
        long total = 0;
        int n;
        while ((n = vfs_read(0, buf, sizeof(buf))) > 0) { h = fnv(h, buf, n); total += n; }
        printf("sum: %ld bytes, checksum %08x%08x\n", total, (unsigned)(h >> 32), (unsigned)h);
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "churn")) {
        memset(buf, 'c', sizeof(buf));
        for (unsigned i = 0;; i++) {
            int fd = vfs_open(argv[2], VO_WRITE | VO_CREAT | ((i & 7) ? VO_APPEND : VO_TRUNC));
            if (fd < 0) continue;
            vfs_write(fd, buf, 1 + (i * 37) % sizeof(buf));
            SC1(SYS_fsync, fd);
            vfs_close(fd);
        }
    }
    if (argc > 1 && !strcmp(argv[1], "spew")) { for (;;) printf("spew spew spew spew spew spew spew spew\n"); }
    if (argc > 2 && (!strcmp(argv[1], "stain") || !strcmp(argv[1], "clean"))) {
        long mb = atoi(argv[2]), found = 0;
        bool stain = argv[1][0] == 's';
        uint64_t *m = (uint64_t *)SC5(SYS_mmap, 0, mb << 20, 3, 0x22, -1);         /* fresh pages, not the heap */
        if ((long)m <= 0) { printf("no memory for %ld MB\n", mb); return 1; }
        for (long o = 0; o < (mb << 20) / 8; o++) {
            if (stain) m[o] = STAIN;
            else found += m[o] != 0;
        }
        if (stain) printf("stained %ld MB\n", mb);
        else printf("looked at %ld MB of fresh memory: %ld words that are not zero\n", mb, found);
        return found != 0;
    }
    return -1;
}

/* What a descriptor, and an open, may do must follow the mode it was opened with */
static int fdmode(void)
{
    int bad = 0;
    char buf[32];
#define MODE(what, ok) do { if (!(ok)) { printf("  FAIL %s\n", what); bad++; } } while (0)
    const char *file = "/tmp/fdmode-root", *own = "/tmp/fdmode-own";
    struct { const void *base; uint64_t len; } iov = { "x", 1 };
    int fd = vfs_open(file, VO_READ);
    MODE("open for reading", fd >= 0);
    MODE("write on a read-only descriptor", vfs_write(fd, "x", 1) == -C3_EBADF);
    MODE("pwrite", SC4(SYS_pwrite64, fd, "x", 1, 0) == -C3_EBADF);
    MODE("writev", SC3(SYS_writev, fd, &iov, 1) == -C3_EBADF);
    MODE("ftruncate", SC2(SYS_ftruncate, fd, 0) == -C3_EBADF);
    int d = (int)SC1(SYS_dup, fd);
    MODE("write on a duplicate", vfs_write(d, "x", 1) == -C3_EBADF);
    vfs_close(d);
    vfs_close(fd);
    MODE("O_RDONLY|O_TRUNC", SC4(SYS_openat, -100, file, 01000, 0) == -C3_EACCES);
    MODE("O_RDONLY|O_APPEND", SC4(SYS_openat, -100, file, 02000, 0) == -C3_EACCES);
    MODE("open for writing", SC4(SYS_openat, -100, file, 1, 0) == -C3_EACCES);
    MODE("create where the folder is not writable", vfs_open("/etc/fdmode-new", VO_READ | VO_CREAT) == -C3_EACCES);
    fd = vfs_open(file, VO_READ);
    MODE("the file is unchanged", vfs_read(fd, buf, sizeof(buf)) == 9 && !memcmp(buf, "original\n", 9));
    vfs_close(fd);
    fd = vfs_open(own, VO_WRITE | VO_CREAT | VO_TRUNC);
    MODE("own file, write only", vfs_write(fd, "mine", 4) == 4 && vfs_read(fd, buf, 4) == -C3_EBADF);
    vfs_close(fd);
    fd = vfs_open(own, VO_READ);
    MODE("own file, read only", vfs_write(fd, "x", 1) == -C3_EBADF && vfs_read(fd, buf, 4) == 4);
    vfs_close(fd);
    vfs_remove(own);
    fd = vfs_open("/proc/meminfo", VO_READ);
    MODE("/proc", fd >= 0 && vfs_write(fd, "x", 1) == -C3_EBADF);
    vfs_close(fd);
    fd = vfs_open("/dev/null", VO_READ);
    MODE("/dev, read only", fd >= 0 && vfs_write(fd, "x", 1) == -C3_EBADF);
    vfs_close(fd);
    fd = vfs_open("/dev/null", VO_WRITE);
    MODE("/dev, write only", fd >= 0 && vfs_write(fd, "x", 1) == 1 && vfs_read(fd, buf, 1) == -C3_EBADF);
    vfs_close(fd);
#undef MODE
    printf("fdmode: %s (uid %d)\n", bad ? "FAILED" : "all passed", (int)SC0(SYS_getuid));
    return bad != 0;
}

static int test(void)
{
    int bad = 0;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)
    char buf[64];
    CHECK("write file", file_write("/tmp/hello.txt", "MeoOS process\n", 14) == 14);
    memset(buf, 0, sizeof(buf));
    CHECK("read file", file_read("/tmp/hello.txt", buf, sizeof(buf)) == 14 && !strcmp(buf, "MeoOS process\n"));
    struct vstat st;
    CHECK("stat", vfs_stat("/tmp/hello.txt", &st) == 0 && st.size == 14 && st.type == VT_FILE);
    int fd = vfs_open("/tmp/hello.txt", VO_READ);
    CHECK("seek", fd >= 0 && vfs_seek(fd, 6, 0) == 6 && vfs_read(fd, buf, 7) == 7 && !memcmp(buf, "process", 7));
    CHECK("rmdir of a file is refused", SC3(SYS_unlinkat, -100, "/tmp/hello.txt", 0x200) == -C3_ENOTDIR
                                        && vfs_stat("/tmp/hello.txt", &st) == 0);
    vfs_mkdir("/tmp/empty.d");
    CHECK("unlink of a folder is refused", SC3(SYS_unlinkat, -100, "/tmp/empty.d", 0) == -C3_EISDIR
                                        && vfs_stat("/tmp/empty.d", &st) == 0);
    CHECK("unlinkat refuses an unknown flag", SC3(SYS_unlinkat, -100, "/tmp/empty.d", 0x400) == -C3_EINVAL);
    CHECK("vfs_remove removes an empty folder", vfs_remove("/tmp/empty.d") == 0 && vfs_stat("/tmp/empty.d", &st) != 0);
    CHECK("brk refuses a value that would round to 0", SC1(SYS_brk, ~0ul) == SC1(SYS_brk, 0));
    CHECK("fcntl keeps O_NONBLOCK", SC3(SYS_fcntl, fd, 4, 04000) == 0 && SC2(SYS_fcntl, fd, 3) == 04000
                                    && SC3(SYS_fcntl, fd, 4, 0) == 0 && SC2(SYS_fcntl, fd, 3) == 0);
    int on = 1, fd2 = (int)SC1(SYS_dup, fd);                /* FIONBIO is the same switch, shared with duplicates */
    CHECK("FIONBIO and dup share O_NONBLOCK", fd2 >= 0 && SC3(SYS_ioctl, fd, 0x5421, &on) == 0
                                    && SC2(SYS_fcntl, fd, 3) == 04000 && SC2(SYS_fcntl, fd2, 3) == 04000
                                    && SC3(SYS_fcntl, fd2, 4, 0) == 0 && SC2(SYS_fcntl, fd, 3) == 0);
    if (fd2 >= 0) vfs_close(fd2);
    vfs_close(fd);
    CHECK("append", file_append("/tmp/hello.txt", "more\n", 5) == 5 && vfs_stat("/tmp/hello.txt", &st) == 0 && st.size == 19);
    int d = vfs_opendir("/tmp"), found = 0;
    struct vdirent de;
    while (d >= 0 && vfs_readdir(d, &de) == 1) if (!strcmp(de.name, "hello.txt") && de.size == 19) found = 1;
    if (d >= 0) vfs_close(d);
    CHECK("list directory", found);
    /* hard links: a second name, the count in stat, the data kept by the other name; never a folder */
    CHECK("link", SC5(SYS_linkat, -100, "/tmp/hello.txt", -100, "/tmp/hello.lnk", 0) == 0
                  && vfs_stat("/tmp/hello.lnk", &st) == 0 && st.nlink == 2 && st.size == 19);
    CHECK("link to a name in use is refused", SC5(SYS_linkat, -100, "/tmp/hello.txt", -100, "/tmp/hello.lnk", 0) == -C3_EEXIST);
    CHECK("link of a folder is refused", vfs_mkdir("/tmp/empty.d") == 0
                  && SC5(SYS_linkat, -100, "/tmp/empty.d", -100, "/tmp/empty.lnk", 0) == -C3_EPERM && vfs_remove("/tmp/empty.d") == 0);
    CHECK("linkat refuses an unknown flag", SC5(SYS_linkat, -100, "/tmp/hello.txt", -100, "/tmp/x.lnk", 1) == -C3_EINVAL);
    CHECK("a linked file outlives one name", vfs_remove("/tmp/hello.lnk") == 0 && vfs_stat("/tmp/hello.txt", &st) == 0
                  && st.nlink == 1 && st.size == 19);
    CHECK("rename", vfs_rename("/tmp/hello.txt", "/tmp/hello2.txt") == 0 && vfs_stat("/tmp/hello.txt", &st) == -C3_ENOENT);
    CHECK("remove", vfs_remove("/tmp/hello2.txt") == 0 && vfs_stat("/tmp/hello2.txt", &st) < 0);
    CHECK("bad pointer is refused", SC3(SYS_write, 1, 0x1000, 4) == -C3_EFAULT && SC3(SYS_read, 0, KERNEL_ADDRESS, 0) <= 0
                                    && SC3(SYS_write, 1, KERNEL_ADDRESS, 4) == -C3_EFAULT);
    CHECK("KeyApp's calls refuse every other program", SC2(C3_keyapp_account, buf, sizeof(buf)) == -C3_EACCES
                                    && SC1(C3_keyapp_verify, "guess") == -C3_EACCES
                                    && SC3(C3_keyapp_vault_dir, buf, sizeof(buf), 1) == -C3_EACCES);
    CHECK("unknown call", SC0(999) == -C3_ENOSYS);
    CHECK("ENODEV has its text", !strcmp(vfs_strerror(-C3_ENODEV), "No such device"));
    CHECK("set_tls loads the thread pointer", tls_loads());
    char *big = malloc(3 * 1024 * 1024);
    int sum = 0;
    if (big) { for (int i = 0; i < 3 * 1024 * 1024; i += 4096) { big[i] = (char)i; sum += big[i] == (char)i; } }
    CHECK("3 MB heap", big && sum == 768);
    free(big);
    char *keep = malloc(100), *small = NULL;
    if (keep) strlcpy(keep, "still here", 100);
    volatile size_t huge = (size_t)-1;                      /* volatile: the compiler must not judge the sizes */
    errno = 0;
    CHECK("malloc refuses a size that would wrap", !malloc(huge) && errno == C3_ENOMEM && !malloc(huge - 8));
    errno = 0;
    CHECK("calloc refuses a product that overflows", !calloc(huge / 2, 4) && errno == C3_ENOMEM);
    errno = 0;
    CHECK("realloc that fails leaves the block", keep && !realloc(keep, huge) && errno == C3_ENOMEM
                                                 && !strcmp(keep, "still here"));
    CHECK("the heap works after refusals", (small = malloc(1000)) != NULL && memset(small, 1, 1000));
    free(small);
    free(keep);
    CHECK("mmap refuses a length that would wrap", SC5(SYS_mmap, 0, huge, 3, 0x22, -1) == -C3_EINVAL
                                                   && SC5(SYS_mmap, 0, huge - 4094, 3, 0x22, -1) == -C3_EINVAL);
    char *m = (char *)SC5(SYS_mmap, 0, 65536, 3, 0x22, -1);
    CHECK("mmap", (long)m > 0 && m[0] == 0 && (m[65535] = 7) == 7 && SC2(SYS_munmap, m, 65536) == 0);
    uint32_t t0 = millis();
    sleep_ms(50);
    uint32_t dt = millis() - t0;
    if (!(dt >= 50 && dt < 300)) printf("  (slept %u ms, hz %u)\n", (unsigned)dt, (unsigned)c3_sys()->timer_hz);
    CHECK("sleep and clock", dt >= 50 && dt < 300);
    int64_t ts[2] = { 0, 0 };
    CHECK("clock_gettime", SC2(SYS_clock_gettime, 1, ts) == 0 && (ts[0] > 0 || ts[1] > 0));
    char un[6][65];
    CHECK("uname", SC1(SYS_uname, un) == 0 && !strcmp(un[0], "MeoOS"));
    struct c3_call calls[3];
    memset(calls, 0, sizeof(calls));
    calls[0].nr = SYS_getpid; calls[1].nr = SYS_getuid; calls[2].nr = 999;
    CHECK("batch of 3 calls in one trap", c3_batch(calls, 3) == 3 && calls[0].result == getpid() && calls[2].result == -C3_ENOSYS);
    CHECK("getrandom", SC3(SYS_getrandom, buf, 16, 1) == 16 && SC3(SYS_getrandom, buf, 16, 0x100) == -C3_EINVAL);
    const char *data = getenv("C3_APPDATA");
    CHECK("environment (C3_APPDATA is <home>/.appdata/<id>)", data && strstr(data, "/.appdata/chello"));
    CHECK("HOME is set and the data folder exists", getenv("HOME") && data && vfs_stat(data, &st) == 0 && st.type == VT_DIR);
    const char *cache_argv[] = { "chello", "cache", NULL }, *cache_envp[] = { "XDG_CACHE_HOME=/tmp/another", NULL };
    struct c3_spawn cache_req = { .program = "chello", .argv = cache_argv, .envp = cache_envp };
    int cache_status = -1, cache_pid = c3_spawn(&cache_req);
    CHECK("XDG_CACHE_HOME is <data folder>/cache, not the parent's", cache_pid > 0 && waitpid(cache_pid, &cache_status, 0) == cache_pid
                                                                     && cache_status == 0);
    int s1 = vfs_open("/tmp/dup.txt", VO_WRITE | VO_CREAT), s2 = (int)SC1(SYS_dup, s1);
    vfs_close(s1);                                          /* the file stays open through its duplicate */
    CHECK("dup keeps the file open", s1 >= 0 && s2 >= 0 && vfs_write(s2, "x", 1) == 1 && vfs_close(s2) == 0
                                     && vfs_stat("/tmp/dup.txt", &st) == 0 && st.size == 1 && vfs_remove("/tmp/dup.txt") == 0);
    printf("%s\n", bad ? "FAILED" : "all tests passed");
    return bad;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "test")) return test();
    if (argc > 1 && !strcmp(argv[1], "fdmode")) return fdmode();
    int r = more_tests(argc, argv);
    if (r >= 0) return r;
    if (argc > 1 && !strcmp(argv[1], "crash")) { *(volatile int *)0 = 1; return 1; }
    if (argc > 1 && !strcmp(argv[1], "kernel")) { printf("%d\n", *(volatile int *)KERNEL_ADDRESS); return 1; }
    if (argc > 1 && !strcmp(argv[1], "hog")) {
        long n = 0;
        for (;;) { char *p = malloc(1 << 20); if (!p) break; memset(p, 1, 1 << 20); n++; }
        printf("got %ld MB before the system said no\n", n);
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "fill")) {             /* every page gets a value derived from its address */
        long mb = atoi(argv[2]), bad = 0;
        uint64_t **blocks = malloc((size_t)mb * sizeof(*blocks));
        for (long i = 0; blocks && i < mb; i++) {
            blocks[i] = malloc(1 << 20);
            if (!blocks[i]) { printf("no memory after %ld MB\n", i); return 1; }
            for (long o = 0; o < (1 << 20) / 8; o += 512) {
                blocks[i][o] = (uint64_t)(uintptr_t)&blocks[i][o] * 0x9E3779B97F4A7C15ull;
                blocks[i][o + 1] = ~blocks[i][o];
            }
        }
        struct vstat hold;
        while (argc > 3 && vfs_stat(argv[3], &hold)) sleep_ms(200);
        for (long i = 0; blocks && i < mb; i++)
            for (long o = 0; o < (1 << 20) / 8; o += 512) {
                bool ok = blocks[i][o] == (uint64_t)(uintptr_t)&blocks[i][o] * 0x9E3779B97F4A7C15ull && blocks[i][o + 1] == ~blocks[i][o];
                if (!ok && !bad) printf("bad page at %p: %lx %lx\n", (void *)&blocks[i][o], (unsigned long)blocks[i][o], (unsigned long)blocks[i][o + 1]);
                bad += !ok;
            }
        printf("filled %ld MB, %ld bad pages\n", blocks ? mb : 0, bad);
        return bad != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "private")) {          /* PRIVATE_KB and RSS_KB at four points */
        long priv[4], rss[4];
        own_memory(&priv[0], &rss[0]);
        volatile char *block = malloc(8 << 20);
        if (!block) return 1;
        for (long o = 0; o < (8 << 20); o += 4096) block[o] = 1;
        own_memory(&priv[1], &rss[1]);
        int w = win_create("Counted window", 300, 160);
        struct gfx_surface s;
        if (w < 0 || win_surface(w, &s)) { printf("no window (is the display server running?)\n"); return 1; }
        own_memory(&priv[2], &rss[2]);
        win_close(w);
        own_memory(&priv[3], &rss[3]);
        printf("private: %ld %ld %ld %ld rss %ld %ld %ld %ld surface %ld\n", priv[0], priv[1], priv[2], priv[3],
               rss[0], rss[1], rss[2], rss[3], ((long)s.stride * s.h * 4 + 4095) / 4096 * 4);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "gui")) {              /* a window drawn from C; "gui leave" exits without closing it */
        int n = argc > 2 ? atoi(argv[2]) : 1, ok = 0;
        for (int i = 0; i < (n > 0 ? n : 1); i++) {
            int w = win_create("C window", 300, 160);
            struct gfx_surface s;
            if (w < 0 || win_surface(w, &s)) { printf("no window (is the display server running?)\n"); return 1; }
            gfx_clear(&s, GFX_RGB(245, 245, 248));
            gfx_rrect(&s, 20, 20, 260, 60, 8, GFX_RGB(10, 132, 255));
            gfx_text(&s, GFX_BOLD, 36, 40, "Drawn by a C process", GFX_RGB(255, 255, 255));
            win_present(w);
            struct win_event ev;
            win_wait(w, &ev, n > 0 ? 30 : 3000);
            if (argc > 3) return 0;
            win_close(w);
            ok++;
        }
        printf("%d windows opened and closed\n", ok);
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "spin")) {
        uint32_t end = millis() + (uint32_t)atoi(argv[2]);
        volatile uint64_t n = 0;
        while ((int32_t)(end - millis()) > 0) for (int i = 0; i < 1000; i++) n++;
        printf("spin: %u thousand\n", (unsigned)(n / 1000));
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "smp")) return smp_check((uint64_t)atoi(argv[2]), argc > 3 ? (uint32_t)atoi(argv[3]) : 5);
    if (argc > 1 && !strcmp(argv[1], "bench")) {
        uint64_t t0 = micros();
        for (int i = 0; i < 100000; i++) SC0(SYS_getpid);
        uint64_t t1 = micros();
        printf("100000 system calls: %u us (%u ns each)\n", (unsigned)(t1 - t0), (unsigned)((t1 - t0) / 100));
        volatile char *block = malloc(16 << 20);                /* pages appear when first touched */
        if (!block) return 1;
        t0 = micros();
        for (long o = 0; o < (16 << 20); o += 4096) block[o] = 1;
        t1 = micros();
        printf("4096 page faults: %u us (%u ns each)\n", (unsigned)(t1 - t0), (unsigned)((t1 - t0) * 1000 / 4096));
        return 0;
    }
    printf("Hello, %s! I am process %d.\n", argc > 1 ? argv[1] : "world", getpid());
    return 0;
}
