/* TEST PROGRAM (user/tests): ppoll, eventfd2 and the window descriptor, driven by tools/proc-test.py. Its
 * children are itself.
 *   polltest            everything but the two below
 *   polltest tty        waits for a key on its terminal (the driver types one)
 *   polltest storm      10000 round trips between two processes, each woken by ppoll: none may be lost
 *   polltest wait <how> waits for ever in ppoll or epoll, to be killed by the shell command pollslot
 * Children: "polltest write <ms>" writes a byte to fd 1 after ms, "polltest add <ms>" adds 5 to the eventfd on
 * fd 3, "polltest hang" polls its empty fd 0 for ever, "polltest echo" sends every byte of fd 0 back on fd 1,
 * "polltest noperm" runs without permissions. */
#include "c3os.h"
#include "c3sys.h"
#include "pty_syscall.h"
#include "win.h"

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

#define STORM 10000

/* Poll one descriptor: its revents, 0 when the time is up, or the negative errno */
static int one(int fd, int events, int timeout_ms)
{
    struct c3_pollfd p = { fd, (int16_t)events, 0 };
    int n = c3_poll(&p, 1, timeout_ms);
    return n < 0 ? n : n ? p.revents : 0;
}

/* Start "polltest <mode> <ms>" with these descriptors on 0, 1 and 3 (-1: not listed) */
static int child(const char *mode, const char *ms, int in, int out, int fd3, uint32_t flags)
{
    const char *argv[] = { "polltest", mode, ms, NULL };
    struct c3_spawn_fd fds[3];
    struct c3_spawn req = { .program = "polltest", .argv = argv, .fds = fds, .flags = flags };
    int want[3] = { in, out, fd3 }, at[3] = { 0, 1, 3 };
    for (int i = 0; i < 3; i++)
        if (want[i] >= 0) fds[req.fd_count++] = (struct c3_spawn_fd){ want[i], at[i] };
    return c3_spawn(&req);
}

static int ended(int pid)
{
    int status = -1;
    return waitpid(pid, &status, 0) == pid ? status : -1;
}

/* pselect6(): read, write and exceptional as sets of bits */
static long select3(int n, uint64_t *r, uint64_t *w, const int64_t *ts)
{
    return c3_syscall(72, n, (long)r, (long)w, 0, (long)ts, 0);
}

static void bit_sets(void)
{
    int p[2];
    const int64_t now[2] = { 0, 0 };
    pipe2(p, 0);
    uint64_t r = 1ull << p[0], w = 1ull << p[1];
    long n = select3(p[1] + 1, &r, &w, now);
    CHECK("pselect6: an empty pipe is writable, not readable", n == 1 && !r && w == 1ull << p[1]);
    vfs_write(p[1], "x", 1);
    r = 1ull << p[0];
    n = select3(p[1] + 1, &r, NULL, NULL);
    CHECK("pselect6: data makes it readable", n == 1 && r == 1ull << p[0]);
    vfs_close(p[0]);
    vfs_close(p[1]);
    r = 1ull << p[0];
    CHECK("pselect6: a closed descriptor is refused", select3(p[1] + 1, &r, NULL, now) == -C3_EBADF);
}

static void pipes(void)
{
    static char block[4096];
    int p[2];
    pipe2(p, C3_O_NONBLOCK);
    CHECK("an empty pipe: not readable, writable", one(p[0], C3_POLLIN, 0) == 0 && one(p[1], C3_POLLOUT, 0) == C3_POLLOUT);
    vfs_write(p[1], "x", 1);
    CHECK("data makes it readable", one(p[0], C3_POLLIN | C3_POLLOUT, 0) == C3_POLLIN);
    while (vfs_write(p[1], block, sizeof(block)) > 0) { }
    CHECK("a full pipe is not writable", one(p[1], C3_POLLOUT, 0) == 0);
    vfs_read(p[0], block, sizeof(block));
    CHECK("and is again after a read", one(p[1], C3_POLLOUT, 0) == C3_POLLOUT);
    vfs_close(p[1]);
    CHECK("writer gone: readable while there is data, and hung up", one(p[0], C3_POLLIN, 0) == (C3_POLLIN | C3_POLLHUP));
    while (vfs_read(p[0], block, sizeof(block)) > 0) { }
    CHECK("then only hung up, asked for or not", one(p[0], 0, 1000) == C3_POLLHUP);
    vfs_close(p[0]);
    pipe2(p, 0);
    vfs_close(p[0]);
    CHECK("reader gone: the writing end reports an error", one(p[1], 0, 1000) == C3_POLLERR);
    vfs_close(p[1]);
}

static void timeouts(void)
{
    int p[2];
    pipe2(p, 0);
    static const int ms[] = { 1, 20, 100, 1000 };
    for (int i = 0; i < 4; i++) {
        uint32_t t0 = millis();
        int r = one(p[0], C3_POLLIN, ms[i]);
        uint32_t took = millis() - t0;
        printf("  timeout %d ms took %u ms\n", ms[i], (unsigned)took);
        CHECK("a timeout is neither early nor far too late", r == 0 && took + 1 >= (uint32_t)ms[i] && took < (uint32_t)ms[i] + 100);
    }
    CHECK("no descriptors: a sleep", c3_poll(NULL, 0, 20) == 0);
    vfs_close(p[0]);
    vfs_close(p[1]);
}

static void many(void)
{
    int p[14][2];
    struct c3_pollfd set[33];
    for (int i = 0; i < 14; i++) {
        pipe2(p[i], 0);
        set[i] = (struct c3_pollfd){ p[i][0], C3_POLLIN, 0 };
    }
    set[14] = (struct c3_pollfd){ -1, C3_POLLIN, 99 };
    set[15] = (struct c3_pollfd){ 31, C3_POLLIN, 0 };
    CHECK("a closed descriptor is reported, a negative one skipped",
          c3_poll(set, 16, 0) == 1 && set[15].revents == C3_POLLNVAL && set[14].revents == 0);
    CHECK("nothing among 14 pipes", c3_poll(set, 14, 10) == 0);
    vfs_write(p[11][1], "x", 1);
    CHECK("the one with data among them", c3_poll(set, 14, 1000) == 1 && set[11].revents == C3_POLLIN && !set[10].revents);
    CHECK("more entries than the limit of descriptors are refused", c3_poll(set, 257, 0) == -C3_EINVAL);
    for (int i = 0; i < 14; i++) { vfs_close(p[i][0]); vfs_close(p[i][1]); }
}

static void others(void)
{
    char c;
    int p[2];
    pipe2(p, 0);
    int pid = child("write", "200", -1, p[1], -1, 0);
    vfs_close(p[1]);
    uint32_t t0 = millis();
    int r = one(p[0], C3_POLLIN, 10000);
    CHECK("woken by another process", (r & C3_POLLIN) && millis() - t0 >= 150 && millis() - t0 < 5000 && vfs_read(p[0], &c, 1) == 1);
    CHECK("the writer ends", pid > 0 && ended(pid) == 0);
    vfs_close(p[0]);

    pipe2(p, 0);
    pid = child("hang", "0", p[0], -1, -1, 0);
    sleep_ms(200);
    proc_kill(pid);
    int status = ended(pid);
    CHECK("a process is killed while it waits", pid > 0 && status == 9);
    vfs_write(p[1], "x", 1);                    /* the dead waiter must not disturb a later one */
    CHECK("and the pipe works on", one(p[0], C3_POLLIN, 0) == C3_POLLIN);
    vfs_close(p[0]);
    vfs_close(p[1]);
}

static void events(void)
{
    uint64_t v = 0;
    int e = c3_eventfd(3, C3_EFD_NONBLOCK);
    CHECK("an eventfd with a count is readable and writable", e >= 0 && one(e, C3_POLLIN | C3_POLLOUT, 0) == (C3_POLLIN | C3_POLLOUT));
    CHECK("a read takes the whole count", vfs_read(e, &v, 8) == 8 && v == 3);
    CHECK("then it would block", vfs_read(e, &v, 8) == -C3_EAGAIN && one(e, C3_POLLIN, 0) == 0);
    v = 2;
    vfs_write(e, &v, 8);
    vfs_write(e, &v, 8);
    CHECK("writes add up", vfs_read(e, &v, 8) == 8 && v == 4);
    CHECK("less than 8 bytes is refused", vfs_read(e, &v, 4) == -C3_EINVAL && vfs_write(e, &v, 4) == -C3_EINVAL);
    v = UINT64_MAX - 1;
    vfs_write(e, &v, 8);
    v = 1;
    CHECK("a full counter takes no more", vfs_write(e, &v, 8) == -C3_EAGAIN && one(e, C3_POLLOUT, 0) == 0);
    vfs_close(e);
    e = c3_eventfd(2, C3_EFD_SEMAPHORE | C3_EFD_NONBLOCK);
    CHECK("semaphore mode gives one at a time", vfs_read(e, &v, 8) == 8 && v == 1 && vfs_read(e, &v, 8) == 8 && v == 1
                                                && vfs_read(e, &v, 8) == -C3_EAGAIN);
    vfs_close(e);
    e = c3_eventfd(0, 0);
    int pid = child("add", "200", -1, -1, e, 0);
    CHECK("a blocking read waits for another process", vfs_read(e, &v, 8) == 8 && v == 5);
    CHECK("which ends", pid > 0 && ended(pid) == 0);
    vfs_close(e);
}

static void windows(void)
{
    struct win_event ev;
    int w1 = win_create("polltest", 200, 100), fd = win_event_fd();
    CHECK("a window and its descriptor", w1 >= 0 && fd >= 0);
    if (w1 < 0 || fd < 0) return;
    sleep_ms(300);
    while (win_wait(w1, &ev, 0) == 1) { }
    int p[2];
    pipe2(p, 0);
    struct c3_pollfd set[2] = { { fd, C3_POLLIN, 0 }, { p[0], C3_POLLIN, 0 } };
    CHECK("no event, no data: the time runs out", c3_poll(set, 2, 100) == 0);
    int pid = child("write", "100", -1, p[1], -1, 0);
    CHECK("window plus pipe: the pipe wakes it", c3_poll(set, 2, 5000) == 1 && set[1].revents == C3_POLLIN);
    char c;
    vfs_read(p[0], &c, 1);
    ended(pid);
    int w2 = win_create("polltest 2", 200, 100);        /* takes the focus: the first window is told */
    CHECK("window plus pipe: a window event wakes it", c3_poll(set, 2, 5000) >= 1 && set[0].revents == C3_POLLIN);
    sleep_ms(300);
    while (win_wait(w1, &ev, 0) == 1) { }
    while (win_wait(w2, &ev, 0) == 1) { }
    CHECK("with the events taken it is quiet again", !win_events_buffered() && one(fd, C3_POLLIN, 0) == 0);
    win_close(w2);
    win_close(w1);
    vfs_close(fd);
    vfs_close(p[0]);
    vfs_close(p[1]);
}

static void terminals_and_devices(void)
{
    int null = vfs_open("/dev/null", VO_READ);
    CHECK("a device file is ready", one(null, C3_POLLIN, 0) == C3_POLLIN);
    vfs_close(null);
    static unsigned char bytes[4096];
    int u = vfs_open("/dev/urandom", VO_READ | VO_WRITE);
    int got_all = vfs_read(u, bytes, sizeof(bytes));
    int seen = 0;
    for (unsigned i = sizeof(bytes) - 256; i < sizeof(bytes); i++) seen |= bytes[i];
    CHECK("/dev/urandom gives all that is asked for", u >= 0 && got_all == (int)sizeof(bytes) && seen != 0);
    CHECK("and takes what is written to it", vfs_write(u, "seed", 4) == 4);
    vfs_close(u);
    int full = vfs_open("/dev/full", VO_READ | VO_WRITE);
    bytes[0] = 1;
    CHECK("/dev/full reads zeros and has no room", full >= 0 && vfs_read(full, bytes, 16) == 16 && !bytes[0] &&
                                                   vfs_write(full, "x", 1) == -28);
    vfs_close(full);
    int tty = vfs_open("/dev/tty", VO_WRITE);
    CHECK("/dev/tty is the terminal", tty >= 0 && vfs_write(tty, "", 0) == 0);
    vfs_close(tty);
    int h = (int)SC0(SYS_PTY_OPEN);             /* the master end: a descriptor */
    CHECK("a pty", h >= 0);
    if (h < 0) return;
    CHECK("its master is writable, with nothing to read", one(h, C3_POLLIN | C3_POLLOUT, 0) == C3_POLLOUT);
    CHECK("a session starts", SC3(SYS_ioctl, h, PTY_IOC_SPAWN, "sleep 1; echo polled") > 0);
    char out[128];
    int got = 0, r = 0;
    for (int i = 0; i < 10 && !(r & C3_POLLHUP); i++) {
        r = one(h, C3_POLLIN, 5000);
        if (r <= 0) break;
        long n = SC4(SYS_PTY_READ, h, out + got, sizeof(out) - 1 - got, 0);
        if (n > 0) got += (int)n;
    }
    out[got] = 0;
    CHECK("its output, then its end, wake the poll", strstr(out, "polled") != NULL && (r & C3_POLLHUP));
    vfs_close(h);
}

static void storm(void)
{
    int to[2], from[2];
    pipe2(to, 0);
    pipe2(from, 0);
    int pid = child("echo", "0", to[0], from[1], -1, 0);
    vfs_close(to[0]);
    vfs_close(from[1]);
    int done = 0;
    char c = 'x';
    uint32_t t0 = millis();
    while (done < STORM && vfs_write(to[1], &c, 1) == 1 && (one(from[0], C3_POLLIN, 5000) & C3_POLLIN)
           && vfs_read(from[0], &c, 1) == 1)
        done++;
    printf("  %d round trips in %u ms\n", done, (unsigned)(millis() - t0));
    CHECK("10000 wake-ups each way, none lost", done == STORM);
    vfs_close(to[1]);
    CHECK("the echo ends at the end of its input", pid > 0 && ended(pid) == 0);
    vfs_close(from[0]);
}

/* Sleep on an eventfd that nothing signals: in ppoll(), or in epoll_pwait() (Linux 20, 21, 22) */
static void wait_for_ever(bool epoll)
{
    int e = c3_eventfd(0, 0);
    if (!epoll) {
        one(e, C3_POLLIN, -1);
        return;
    }
    struct { uint32_t events, pad; uint64_t data; } ev = { C3_POLLIN, 0, 0 }, got;
    long ep = SC1(20, 0);
    SC4(21, ep, 1 /* EPOLL_CTL_ADD */, e, &ev);
    SC5(22, ep, &got, 1, -1, 0);
}

int main(int argc, char **argv)
{
    const char *c = argc > 1 ? argv[1] : "";
    if (!strcmp(c, "write")) {
        sleep_ms((uint32_t)atoi(argv[2]));
        return vfs_write(1, "x", 1) != 1;
    }
    if (!strcmp(c, "add")) {
        uint64_t v = 5;
        sleep_ms((uint32_t)atoi(argv[2]));
        return vfs_write(3, &v, 8) != 8;
    }
    if (!strcmp(c, "wait")) { wait_for_ever(argc > 2 && !strcmp(argv[2], "epoll")); return 1; }
    if (!strcmp(c, "hang")) { one(0, C3_POLLIN, -1); return 1; }
    if (!strcmp(c, "echo")) {
        char b;
        while (one(0, C3_POLLIN, -1) > 0 && vfs_read(0, &b, 1) == 1) vfs_write(1, &b, 1);
        return 0;
    }
    if (!strcmp(c, "noperm")) {                 /* ppoll on what it was given works, no new objects */
        return !(one(0, C3_POLLIN, 0) == 0 && c3_eventfd(0, 0) == -C3_EPERM);
    }
    if (!strcmp(c, "tty")) {
        CHECK("an idle terminal is not readable", one(0, C3_POLLIN, 100) == 0);
        printf("polltest: waiting for a key\n");
        CHECK("a typed line wakes the poll", one(0, C3_POLLIN, 20000) == C3_POLLIN);
    } else if (!strcmp(c, "storm")) {
        storm();
    } else {
        pipes();
        bit_sets();
        timeouts();
        many();
        others();
        events();
        windows();
        terminals_and_devices();
        int p[2];
        pipe2(p, 0);
        int pid = child("noperm", "0", p[0], -1, -1, C3_SPAWN_NO_PERMS);
        CHECK("a process without permissions may poll, and nothing else is new", pid > 0 && ended(pid) == 0);
        vfs_close(p[0]);
        vfs_close(p[1]);
    }
    printf("polltest%s%s: %s\n", *c ? " " : "", c, bad ? "FAILED" : "all passed");
    return bad != 0;
}
