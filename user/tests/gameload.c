/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app.
 *
 * gameload: what a game feels (docs/kernel/scheduler.md, "Measuring"; tools/smooth-bench.py).
 *   gameload frames <s> [work_us]   a window over the whole screen that draws every frame and asks to be told when
 *                                   it is shown (win_request_frame), after work_us of computing (default 4000),
 *                                   for s seconds; prints the times between the frames that were shown
 *   gameload taken <s> [work_us]    the same, waiting as the Vulkan layer does (win_frame_taken, without the
 *                                   window's events): only the loop times
 *   gameload full <s> [work_us]     the frames of 'frames' in full screen (win_set_fullscreen), which takes a key
 *                                   press or a click in the window first; the pointer is hidden
 *   gameload hog <threads> <s>      that many threads that only compute, for s seconds: a background load
 *   gameload sleep <n>              n sleeps of 100 us and of 1 ms, and n periods of a 60 Hz loop on an absolute
 *                                   clock (clock_nanosleep with TIMER_ABSTIME): how late each one wakes
 * Every figure is in microseconds. */
#include "c3os.h"
#include "c3sys.h"
#include "c3thread.h"
#include "win.h"
#include "gfx.h"

enum { NR_nanosleep = 101, NR_clock_nanosleep = 115, NR_clock_gettime = 113, CLOCK_MONOTONIC_ = 1, TIMER_ABSTIME_ = 1 };
#define MAX_SAMPLES 4096

static uint64_t now_us(void)
{
    int64_t ts[2];
    SC2(NR_clock_gettime, CLOCK_MONOTONIC_, ts);
    return (uint64_t)ts[0] * 1000000u + (uint64_t)ts[1] / 1000u;
}

static void sleep_us(uint64_t us)
{
    int64_t ts[2] = { (int64_t)(us / 1000000u), (int64_t)(us % 1000000u) * 1000 };
    SC2(NR_nanosleep, ts, 0);
}

static void sleep_until(uint64_t at)
{
    int64_t ts[2] = { (int64_t)(at / 1000000u), (int64_t)(at % 1000000u) * 1000 };
    SC4(NR_clock_nanosleep, CLOCK_MONOTONIC_, TIMER_ABSTIME_, ts, 0);
}

static volatile uint32_t sink;
static void compute(uint64_t us)
{
    uint64_t end = now_us() + us;
    uint32_t x = sink;
    while (now_us() < end)
        for (int i = 0; i < 256; i++) x = x * 1664525u + 1013904223u;
    sink = x;
}

static void sort(uint32_t *v, int n)
{
    for (int gap = n / 2; gap > 0; gap /= 2)
        for (int i = gap; i < n; i++)
            for (int j = i; j >= gap && v[j - gap] > v[j]; j -= gap) { uint32_t t = v[j]; v[j] = v[j - gap]; v[j - gap] = t; }
}

static uint32_t isqrt(uint64_t x)
{
    uint64_t r = 0;
    for (uint64_t bit = 1ull << 62; bit; bit >>= 2)
        if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; } else r >>= 1;
    return (uint32_t)r;
}

/* One line: "<what> n=.. mean=.. sd=.. p50=.. p95=.. p99=.. max=.." (and how many are over `over`, if given) */
static void report(const char *what, uint32_t *v, int n, uint32_t over)
{
    if (!n) { printf("%s n=0\n", what); return; }
    uint64_t sum = 0, sq = 0;
    int above = 0;
    for (int i = 0; i < n; i++) { sum += v[i]; above += over && v[i] > over; }
    uint64_t mean = sum / (uint64_t)n;
    for (int i = 0; i < n; i++) { int64_t d = (int64_t)v[i] - (int64_t)mean; sq += (uint64_t)(d * d); }
    sort(v, n);
    printf("%s n=%d mean=%u sd=%u p50=%u p95=%u p99=%u max=%u", what, n, (unsigned)mean, isqrt(sq / (uint64_t)n),
           v[n / 2], v[(n * 95) / 100], v[(n * 99) / 100], v[n - 1]);
    if (over) printf(" over%u=%d", (unsigned)over, above);
    printf("\n");
}

static uint32_t samples[MAX_SAMPLES];

/* A window that a key press has put in full screen: the system takes it only right after one */
static int full_window(void)
{
    int id = win_create("gameload", 320, 240);
    struct gfx_surface s;
    if (id < 0 || win_surface(id, &s)) return -1;
    gfx_clear(&s, 0x202020u);
    win_present(id);
    printf("gameload: press a key\n");
    struct win_event ev;
    for (;;) {
        if (win_wait(id, &ev, 30000) <= 0) return -1;
        if ((ev.type == WIN_EV_CHAR || ev.type == WIN_EV_MOUSE_DOWN) && !win_set_fullscreen(id, 1)) break;
    }
    win_hide_pointer(id);
    return id;
}

static int frames(int seconds, uint32_t work, bool taken, bool full)
{
    struct win_opts o = { .size = sizeof(o), .flags = WIN_F_COVER, .title = "gameload", .x = 0, .y = 0, .w = 320, .h = 240 };
    int id = full ? full_window() : win_create_ex(&o);
    struct gfx_surface s;
    if (id < 0 || win_surface(id, &s)) { printf("gameload: no window (%d)\n", id); return 1; }
    uint64_t end = now_us() + (uint64_t)seconds * 1000000u, last = 0, loop_last = 0;
    int n = 0, nloop = 0, not_shown = 0;
    static uint32_t loops[MAX_SAMPLES];
    for (uint32_t frame = 0; now_us() < end; frame++) {
        uint64_t t = now_us();
        if (loop_last && nloop < MAX_SAMPLES) loops[nloop++] = (uint32_t)(t - loop_last);
        loop_last = t;
        compute(work);
        gfx_clear(&s, 0x202020u + (frame & 0x3f) * 0x010101u);
        gfx_fill(&s, (int)(frame * 8u % (uint32_t)(s.w > 64 ? s.w - 64 : 1)), s.h / 3, 64, s.h / 3, 0xffcc00u);
        int serial = win_request_frame(id, 0, 0, s.w, s.h);
        if (serial <= 0) { sleep_us(1000); continue; }
        if (taken) {
            if (win_frame_taken(id, serial, 200000) < 0) return 1;
            continue;
        }
        struct win_event ev;
        for (;;) {
            int r = win_wait(id, &ev, 1000);
            if (r < 0) return 1;
            if (r == 0) break;
            if (ev.type == WIN_EV_RESIZE) win_surface(id, &s);
            if (ev.type == WIN_EV_FRAME && (int)ev.key == serial) break;
        }
        if (ev.type != WIN_EV_FRAME) continue;
        if (ev.down == WIN_FRAME_NOT_SHOWN) { not_shown++; continue; }
        uint64_t shown = (uint64_t)ev.ch | (uint64_t)(uint32_t)ev.y << 32;
        if (last && n < MAX_SAMPLES) samples[n++] = (uint32_t)(shown - last);
        last = shown;
    }
    win_close(id);
    printf("gameload frames: %d s, %u us of work per frame, %d frames shown (%d.%d per second), %d not shown\n",
           seconds, (unsigned)work, n + 1, (n + 1) / seconds, (n + 1) * 10 / seconds % 10, not_shown);
    report("frame_interval", samples, n, 20000);
    report("loop_interval", loops, nloop, 20000);
    return 0;
}

static volatile bool hog_stop;
static void *hog_thread(void *arg)
{
    while (!hog_stop) compute(1000);
    return arg;
}

static int hog(int threads, int seconds)
{
    struct c3_thread *t[32];
    int made = 0;
    for (; made < threads - 1 && made < 32; made++)
        if (c3_thread_create(&t[made], hog_thread, NULL, 0)) break;
    compute((uint64_t)seconds * 1000000u);
    hog_stop = true;
    for (int i = 0; i < made; i++) c3_thread_join(t[i]);
    printf("gameload hog: %d threads for %d s\n", made + 1, seconds);
    return 0;
}

static int sleeps(int n)
{
    if (n > MAX_SAMPLES) n = MAX_SAMPLES;
    static const uint32_t lengths[] = { 100, 1000 };
    for (unsigned k = 0; k < 2; k++) {
        for (int i = 0; i < n; i++) {
            uint64_t t = now_us();
            sleep_us(lengths[k]);
            samples[i] = (uint32_t)(now_us() - t - lengths[k]);
        }
        report(k ? "late_sleep_1ms" : "late_sleep_100us", samples, n, 0);
    }
    uint64_t at = now_us();
    for (int i = 0; i < n; i++) {
        at += 16667;
        sleep_until(at);
        uint64_t t = now_us();
        samples[i] = t > at ? (uint32_t)(t - at) : 0;
    }
    report("late_abs_60hz", samples, n, 0);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && (!strcmp(argv[1], "frames") || !strcmp(argv[1], "taken") || !strcmp(argv[1], "full")))
        return frames(atoi(argv[2]) > 0 ? atoi(argv[2]) : 1, argc > 3 ? (uint32_t)atoi(argv[3]) : 4000, argv[1][0] == 't',
                      argv[1][0] == 'f' && argv[1][1] == 'u');
    if (argc >= 4 && !strcmp(argv[1], "hog")) return hog(atoi(argv[2]), atoi(argv[3]));
    if (argc >= 3 && !strcmp(argv[1], "sleep")) return sleeps(atoi(argv[2]));
    printf("usage: gameload frames|taken|full <s> [work_us] | hog <threads> <s> | sleep <n>\n");
    return 2;
}
