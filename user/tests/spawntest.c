/* TEST PROGRAM (user/tests): pipe2, C3_spawn and wait4, driven by tools/proc-test.py. Its children are chello.
 *   spawntest copy     1 MB into "chello filter" and back through pipes, checked byte by byte
 *   spawntest slow     a child writes 1 MB, read slowly
 *   spawntest blocked  a child killed while it waits on a full pipe
 *   spawntest epipe    writing when the reader has gone
 *   spawntest status   exit code, fault, kill, not ended yet, no such child
 *   spawntest many     200 children one after another
 *   spawntest limit    the 17th child is refused
 *   spawntest orphan   ends with children still running;   spawntest parent   sleeps with two (to be killed)
 *   spawntest fds      a child sees only the descriptors listed for it
 *   spawntest shared   one pipe end held by two processes, and reads that would block
 *   spawntest bench    not a test: times 8 MB through a pipe between two processes, and spawn plus wait
 *   spawntest noperm   a child without permissions: every group of calls is refused; one works as a filter */
#include "c3os.h"
#include "c3sys.h"

#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

/* Start chello with up to two arguments; descriptors 0 to 2 as given (-1: not listed) */
static int start(const char *a, const char *b, int in, int out, int err, uint32_t flags)
{
    const char *argv[] = { "chello", a, b, NULL };
    struct c3_spawn_fd fds[3];
    int give[3] = { in, out, err };
    struct c3_spawn req = { .program = "chello", .argv = argv, .fds = fds, .flags = flags };
    for (int i = 0; i < 3; i++)
        if (give[i] >= 0) fds[req.fd_count++] = (struct c3_spawn_fd){ give[i], i };
    return c3_spawn(&req);
}

static int ended(int pid)
{
    int status = -1;
    return waitpid(pid, &status, 0) == pid ? status : -1;
}

/* 'total' bytes through "chello filter", started with these flags; true when they all come back unchanged */
static bool through_filter(long total, uint32_t flags)
{
    int to[2], from[2];
    if (pipe2(to, 0) || pipe2(from, 0)) return false;
    int pid = start("filter", NULL, to[0], from[1], -1, flags);
    vfs_close(to[0]);
    vfs_close(from[1]);
    if (pid < 0) { vfs_close(to[1]); vfs_close(from[0]); return false; }
    fd_nonblock(to[1], true);                   /* both directions at once: neither side may wait for the other */
    fd_nonblock(from[0], true);
    static uint8_t out[8192], in[8192];
    long sent = 0, got = 0;
    bool ok = true, open = true;
    for (int quiet = 0; got < total && quiet < 20000;) {
        bool moved = false;
        if (sent < total) {
            long n = total - sent < (long)sizeof(out) ? total - sent : (long)sizeof(out);
            for (long i = 0; i < n; i++) out[i] = (uint8_t)((sent + i) * 31 + ((sent + i) >> 11));
            int w = vfs_write(to[1], out, (uint32_t)n);
            if (w > 0) { sent += w; moved = true; }
        } else if (open) {
            vfs_close(to[1]);
            open = false;
        }
        int r = vfs_read(from[0], in, sizeof(in));
        if (r == 0) break;
        for (long i = 0; i < r; i++) ok &= in[i] == (uint8_t)((got + i) * 31 + ((got + i) >> 11));
        if (r > 0) { got += r; moved = true; }
        if (moved) quiet = 0;
        else { quiet++; sleep_ms(1); }
    }
    if (open) vfs_close(to[1]);
    vfs_close(from[0]);
    return ended(pid) == 0 && ok && got == total;
}

int main(int argc, char **argv)
{
    const char *c = argc > 1 ? argv[1] : "";
    int bad = 0, p[2], status = 0;
    static char buf[4096];
    if (!strcmp(c, "copy")) CHECK("1 MB through a child and back", through_filter(1 << 20, 0));
    else if (!strcmp(c, "slow")) {
        pipe2(p, 0);
        const char *a[] = { "chello", "gen", "-", "1048576", NULL };
        struct c3_spawn_fd fd = { p[1], 1 };
        struct c3_spawn req = { .program = "chello", .argv = a, .fds = &fd, .fd_count = 1 };
        int pid = c3_spawn(&req);
        vfs_close(p[1]);
        long got = 0;
        for (int r; (r = vfs_read(p[0], buf, sizeof(buf))) > 0; got += r) sleep_ms(1);
        vfs_close(p[0]);
        CHECK("large output, slow reader", got == 1048576 && ended(pid) == 0);
    } else if (!strcmp(c, "blocked")) {
        pipe2(p, 0);
        int pid = start("spew", NULL, -1, p[1], -1, 0);
        sleep_ms(500);
        CHECK("a child on a full pipe is still running", waitpid(pid, &status, C3_WNOHANG) == 0);
        CHECK("and can be killed there", proc_kill(pid) == 0 && ended(pid) == 9);
        vfs_close(p[0]);
        vfs_close(p[1]);
    } else if (!strcmp(c, "epipe")) {
        pipe2(p, 0);
        int pid = start("exit", "0", p[0], -1, -1, 0);
        vfs_close(p[0]);
        CHECK("the reader ends", ended(pid) == 0);
        CHECK("writing to it then is EPIPE", vfs_write(p[1], "x", 1) == -C3_EPIPE);
        vfs_close(p[1]);
    } else if (!strcmp(c, "status")) {
        CHECK("exit code", ended(start("exit", "7", -1, -1, -1, 0)) == 7 << 8);
        CHECK("fault", ended(start("crash", NULL, -1, -1, -1, 0)) == 11);
        int pid = start("sleep", "30000", -1, -1, -1, 0);
        CHECK("not ended yet", waitpid(pid, &status, C3_WNOHANG) == 0);
        CHECK("killed", proc_kill(pid) == 0 && ended(pid) == 9);
        CHECK("waited for once", waitpid(pid, &status, 0) == -C3_ECHILD && waitpid(-1, &status, C3_WNOHANG) == -C3_ECHILD);
        CHECK("not a child", waitpid(1, &status, C3_WNOHANG) == -C3_ECHILD);
    } else if (!strcmp(c, "many")) {
        int ok = 0;
        for (int i = 0; i < 200; i++) {
            int pid = start("exit", "0", -1, -1, -1, 0);
            if (pid < 0 || ended(pid)) break;
            ok++;
        }
        CHECK("200 children started and waited for", ok == 200);
    } else if (!strcmp(c, "limit")) {
        static int pid[C3_SPAWN_CHILDREN_MANY];         /* this program is of the system: the large number */
        int n = 0;
        while (n < C3_SPAWN_CHILDREN_MANY && (pid[n] = start("sleep", "30000", -1, -1, -1, 0)) > 0) n++;
        CHECK("64 children at once", n == C3_SPAWN_CHILDREN_MANY);
        CHECK("the 65th is refused", start("sleep", "30000", -1, -1, -1, 0) == -C3_EAGAIN);
        for (int i = 0; i < n; i++) proc_kill(pid[i]);
        for (int i = 0; i < n; i++) ended(pid[i]);
    } else if (!strcmp(c, "orphan") || !strcmp(c, "parent")) {
        start("sleep", "60000", -1, -1, -1, 0);
        start("sleep", "60000", -1, -1, -1, 0);
        if (c[0] == 'p') sleep_ms(60000);
    } else if (!strcmp(c, "fds")) {
        int f = vfs_open("/tmp/spawntest.fd", VO_WRITE | VO_CREAT | VO_TRUNC);
        char number[8];
        snprintf(number, sizeof(number), "%d", f);
        CHECK("an unlisted descriptor is not there", f >= 3 && ended(start("fd", number, -1, 1, -1, 0)) == 1 << 8);
        const char *a[] = { "chello", "fd", number, NULL };
        struct c3_spawn_fd fd = { f, f };
        struct c3_spawn req = { .program = "chello", .argv = a, .fds = &fd, .fd_count = 1 };
        CHECK("a listed one is", ended(c3_spawn(&req)) == 0);
        vfs_close(f);
        vfs_remove("/tmp/spawntest.fd");
    } else if (!strcmp(c, "shared")) {
        pipe2(p, 0);
        fd_nonblock(p[0], true);
        CHECK("an empty non-blocking pipe gives EAGAIN", vfs_read(p[0], buf, 16) == -C3_EAGAIN);
        CHECK("each end does one direction", vfs_write(p[0], "x", 1) == -C3_EBADF && vfs_read(p[1], buf, 1) == -C3_EBADF);
        int d = (int)SC1(SYS_dup, p[1]);
        vfs_close(p[1]);
        CHECK("the child writes through the end it shares", ended(start("args", "x", -1, d, -1, 0)) == 0
                                                            && vfs_read(p[0], buf, sizeof(buf)) > 0);
        CHECK("its end is not the end of the data", vfs_read(p[0], buf, 16) == -C3_EAGAIN);
        vfs_close(d);
        CHECK("the last holder's close is", vfs_read(p[0], buf, 16) == 0);
        vfs_close(p[0]);
        int full[2];
        pipe2(full, C3_O_NONBLOCK);
        long sent = 0;
        int w;
        while ((w = vfs_write(full[1], buf, sizeof(buf))) > 0 && sent < (1 << 20)) sent += w;
        CHECK("a full non-blocking pipe gives EAGAIN after 64 KB", w == -C3_EAGAIN && sent == 65536);
        vfs_close(full[0]);
        vfs_close(full[1]);
    } else if (!strcmp(c, "bench")) {
        static char block[65536];
        for (int round = 0; round < 3; round++) {
            pipe2(p, 0);
            const char *a[] = { "chello", "blast", "8388608", NULL };
            struct c3_spawn_fd fd = { p[1], 1 };
            struct c3_spawn req = { .program = "chello", .argv = a, .fds = &fd, .fd_count = 1 };
            uint32_t t0 = millis();
            int pid = c3_spawn(&req);
            vfs_close(p[1]);
            long got = 0;
            for (int r; (r = vfs_read(p[0], block, sizeof(block))) > 0; got += r) { }
            uint32_t t1 = millis();
            vfs_close(p[0]);
            CHECK("8 MB arrived", got == 8388608 && ended(pid) == 0);
            printf("bench: 8 MB through a pipe, child start included: %u ms\n", (unsigned)(t1 - t0));
        }
        uint32_t t0 = millis();
        int ok = 0;
        for (int i = 0; i < 100; i++) ok += ended(start("exit", "0", -1, -1, -1, 0)) == 0;
        uint32_t t1 = millis();
        CHECK("100 children", ok == 100);
        printf("bench: spawn and wait of a small program: %u us each\n", (unsigned)(t1 - t0) * 10);
    } else if (!strcmp(c, "noperm")) {
        pipe2(p, 0);                        /* its answers: a pipe, as it cannot be given the terminal */
        int pid = start("noperm", NULL, -1, p[1], -1, C3_SPAWN_NO_PERMS);
        vfs_close(p[1]);
        for (int r; (r = vfs_read(p[0], buf, sizeof(buf) - 1)) > 0; ) { buf[r] = 0; printf("%s", buf); }
        vfs_close(p[0]);
        CHECK("refused calls", pid > 0 && ended(pid) == 0);
        CHECK("still a filter", through_filter(100000, C3_SPAWN_NO_PERMS));
        int f = vfs_open("/tmp/spawntest.ro", VO_WRITE | VO_CREAT | VO_TRUNC);
        vfs_write(f, "original\n", 9);
        vfs_close(f);
        f = vfs_open("/tmp/spawntest.ro", VO_READ);
        const char *a[] = { "chello", "rofd", "3", NULL };
        struct c3_spawn_fd give = { f, 3 };
        struct c3_spawn req = { .program = "chello", .argv = a, .fds = &give, .fd_count = 1, .flags = C3_SPAWN_NO_PERMS };
        CHECK("a file given read-only cannot be changed", ended(c3_spawn(&req)) == 0);
        vfs_close(f);
        vfs_remove("/tmp/spawntest.ro");
        CHECK("the terminal cannot be handed to it", start("exit", "0", 0, -1, -1, C3_SPAWN_NO_PERMS) == -C3_EINVAL);
    } else return 2;
    printf("%s: %s\n", c, bad ? "FAILED" : "all passed");
    return bad != 0;
}
