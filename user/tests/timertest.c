/* TEST PROGRAM (user/tests): timerfd through the Linux system calls, driven by tools/proc-test.py.
 *   timertest                   the checks
 *   timertest clock [seconds]   how sleeps, poll time-outs, timerfd, the clocks and the kernel's tick count
 *                               compare with the hardware counter, over one long sleep of that length */
#include "c3os.h"
#include "c3sys.h"

enum { NR_read = 63, NR_close = 57, NR_timerfd_create = 85, NR_timerfd_settime = 86, NR_timerfd_gettime = 87,
       NR_epoll_create1 = 20, NR_epoll_ctl = 21, NR_epoll_pwait = 22 };
enum { CLOCK_MONOTONIC_ = 1, TFD_NONBLOCK_ = 04000, TFD_ABSTIME_ = 1, EAGAIN_ = 11 };

#define SC(nr, a, b, c, d) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)

struct spec { int64_t every_s, every_ns, value_s, value_ns; };
#define event linux_epoll_event          /* abi.h */

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

static void nap(long ms)
{
    int64_t ts[2] = { ms / 1000, (ms % 1000) * 1000000 };
    SC(101, ts, 0, 0, 0);
}

static uint64_t us_now(void) { return c3_counter() * 1000000 / c3_sys()->timer_hz; }

static uint64_t clock_us(int which)
{
    int64_t ts[2] = { 0, 0 };
    SC(113, which, ts, 0, 0);           /* clock_gettime */
    return (uint64_t)ts[0] * 1000000 + (uint64_t)ts[1] / 1000;
}

/* The kernel's tick count, as /proc/uptime gives it (10 ms steps), in ms */
static uint64_t uptime_ms(void)
{
    char b[48] = { 0 };
    int fd = vfs_open("/proc/uptime", VO_READ);
    if (fd < 0) return 0;
    vfs_read(fd, b, sizeof(b) - 1);
    vfs_close(fd);
    uint64_t v = 0;
    const char *s = b;
    for (; *s >= '0' && *s <= '9'; s++) v = v * 10 + (uint64_t)(*s - '0');
    if (*s == '.') v = v * 100 + (uint64_t)(s[1] - '0') * 10 + (uint64_t)(s[2] - '0');
    return v * 10;
}

/* 'count' sleeps of 'ms': how long they took against the counter. None may be short. */
static void sleeps(long ms, int count)
{
    uint64_t sum = 0, worst = 0, least = ~0ull;
    for (int i = 0; i < count; i++) {
        uint64_t t = us_now();
        nap(ms);
        t = us_now() - t;
        sum += t;
        if (t > worst) worst = t;
        if (t < least) least = t;
    }
    printf("sleep %ld ms: average %llu us, least %llu us, most %llu us\n", ms, (unsigned long long)(sum / (uint64_t)count),
           (unsigned long long)least, (unsigned long long)worst);
    CHECK("no sleep is short", least >= (uint64_t)ms * 1000);
}

static void clocks(long seconds)
{
    uint64_t n = 0, t;
    sleeps(1, 200);
    sleeps(10, 50);
    sleeps(1000, 3);

    int fd = (int)SC(NR_timerfd_create, CLOCK_MONOTONIC_, 0, 0, 0);
    struct c3_pollfd p = { fd, C3_POLLIN, 0 };
    t = us_now();
    c3_poll(&p, 1, 1000);                       /* the timer is not armed: the time-out ends the wait */
    printf("poll 1000 ms: %llu us\n", (unsigned long long)(us_now() - t));

    struct spec often = { 0, 10000000, 0, 10000000 };
    uint64_t passed = 0, late = 0, worst = 0;
    t = us_now();
    SC(NR_timerfd_settime, fd, 0, &often, 0);
    while (passed < 200 && SC(NR_read, fd, &n, 8, 0) == 8) {
        passed += n;
        uint64_t due = passed * 10000, at = us_now() - t;
        uint64_t off = at > due ? at - due : 0;
        late += off;
        if (off > worst) worst = off;
    }
    printf("timerfd every 10 ms, %llu expiries: late %llu us on average, %llu us at worst\n", (unsigned long long)passed,
           (unsigned long long)(late / 200), (unsigned long long)worst);
    SC(NR_close, fd, 0, 0, 0);

    uint64_t c0 = us_now(), m0 = clock_us(CLOCK_MONOTONIC_), r0 = clock_us(0), k0 = uptime_ms();
    nap(seconds * 1000);
    uint64_t c = us_now() - c0, m = clock_us(CLOCK_MONOTONIC_) - m0, r = clock_us(0) - r0, k = uptime_ms() - k0;
    printf("over one sleep of %ld s: counter %llu ms, monotonic %llu ms, wall clock %llu ms, kernel ticks %llu ms\n",
           seconds, (unsigned long long)(c / 1000), (unsigned long long)(m / 1000), (unsigned long long)(r / 1000),
           (unsigned long long)k);
    CHECK("the sleep ended in time", c >= (uint64_t)seconds * 1000000 && c < (uint64_t)seconds * 1000000 + 200000);
    CHECK("the kernel's tick count followed the counter", k + 30 >= c / 1000 && k <= c / 1000 + 30);
    CHECK("the clocks followed the counter", m + 5000 >= c && m <= c + 5000 && r + 5000 >= c && r <= c + 5000);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "clock")) {
        long seconds = 0;
        for (const char *s = argc > 2 ? argv[2] : "10"; *s >= '0' && *s <= '9'; s++) seconds = seconds * 10 + (*s - '0');
        clocks(seconds);
        printf(bad ? "timertest: %d failed\n" : "timertest: clock passed\n", bad);
        return bad;
    }
    uint64_t n = 0;
    struct spec once = { 0, 0, 0, 50000000 }, often = { 0, 20000000, 0, 20000000 }, off = { 0 }, now;
    int t = (int)SC(NR_timerfd_create, CLOCK_MONOTONIC_, TFD_NONBLOCK_, 0, 0);
    CHECK("an unarmed timer has nothing", t >= 0 && SC(NR_read, t, &n, 8, 0) == -EAGAIN_);
    CHECK("armed once: what is left is told", SC(NR_timerfd_settime, t, 0, &once, 0) == 0 &&
          SC(NR_timerfd_gettime, t, &now, 0, 0) == 0 && now.value_ns > 0 && now.value_ns <= 50000000);
    struct c3_pollfd p = { t, C3_POLLIN, 0 };
    CHECK("ppoll is woken when it is due", c3_poll(&p, 1, 2000) == 1 && SC(NR_read, t, &n, 8, 0) == 8 && n == 1 &&
          SC(NR_read, t, &n, 8, 0) == -EAGAIN_);
    SC(NR_timerfd_settime, t, 0, &often, 0);
    nap(210);
    CHECK("a periodic timer counts what passed", SC(NR_read, t, &n, 8, 0) == 8 && n >= 8 && n <= 30);
    int ep = (int)SC(NR_epoll_create1, 0, 0, 0, 0);
    struct event e = { .events = C3_POLLIN, .data = 7 };
    SC(NR_epoll_ctl, ep, 1, t, &e);
    int woken = 0;
    for (int i = 0; i < 5; i++) woken += c3_syscall(NR_epoll_pwait, ep, (long)&e, 1, 2000, 0, 8) == 1 && SC(NR_read, t, &n, 8, 0) == 8;
    CHECK("epoll is woken again and again", woken == 5);
    SC(NR_timerfd_settime, t, 0, &off, 0);
    CHECK("disarmed: nothing more", c3_poll(&p, 1, 100) == 0);
    struct spec past = { 0, 0, 0, 1 };
    SC(NR_timerfd_settime, t, TFD_ABSTIME_, &past, 0);
    CHECK("an absolute time that has passed is due at once", c3_poll(&p, 1, 1000) == 1);
    SC(NR_close, ep, 0, 0, 0);
    SC(NR_close, t, 0, 0, 0);
    printf(bad ? "timertest: %d failed\n" : "timertest: all passed\n", bad);
    return bad;
}
