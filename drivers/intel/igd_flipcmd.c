/* screenflip: page flips on or off, and the test of them on a real machine (docs/graphics/intel-gpu-design.md, "Page
 * flips"). Root only. Flips are off after a boot until this command, or a build with IGD_USE_FLIP=1, turns them on.
 *
 * On hardware: "Status" in docs/graphics/intel-gpu-design.md. */
#include <string.h>
#include "kernel.h"
#include "c3os.h"
#include "page.h"
#include "proc.h"
#include "hal.h"
#include "igd_c3os.h"

#define BARS        3
#define BAR_WIDTH   24
#define BAR_STEP    16          /* pixels a frame */
#define BACKGROUND  0x00202830u
#define BAR_COLOUR  0x00f0f0f0u

struct run {
    uint32_t frames, missed;            /* vertical blanks that passed without a new picture */
    uint32_t hw_frames;                 /* vertical blanks of the run */
    uint64_t us, draw_us, flip_us;
    uint32_t draw_max;
    bool failed;
};

/* One row, then that row over the whole height: what a full-screen present() costs, through the same mapping */
static void draw(uint8_t *px, const struct igd *g, uint32_t *row, uint32_t frame)
{
    for (int x = 0; x < g->width; x++) row[x] = BACKGROUND;
    for (int b = 0; b < BARS; b++) {
        int at = (int)((frame * BAR_STEP + (uint32_t)(b * g->width / BARS)) % (uint32_t)g->width);
        for (int x = 0; x < BAR_WIDTH; x++) row[(at + x) % g->width] = BAR_COLOUR;
    }
    for (int y = 0; y < g->height; y++) memcpy(px + (size_t)y * g->pitch, row, (size_t)g->width * 4);
}

/* Moving bars for 'seconds'. With flips each picture is drawn into the hidden buffer and flipped to; without, into
 * the buffer on the screen, at whatever point of the frame. The driver's lock is taken for each step only, so that
 * the system goes on presenting. */
static struct run bars(uint32_t *row, int seconds, bool flip)
{
    struct run r = { 0 };
    uint64_t begin = platform_time_us(), end = begin + (uint64_t)seconds * 1000000;
    uint32_t first = 0, last = 0;
    int shown = 0;
    for (uint32_t n = 0; platform_time_us() < end && !task_kill_pending(); n++) {
        struct igd *g = igd_c3os_lock();
        if (!g) break;
        if (!g->testing) { igd_c3os_unlock(); r.failed = true; break; }     /* the screen was taken back */
        int to = flip ? !shown : 0;
        if (!n) {
            draw(igd_test_buffer(g, 0), g, row, 0);
            igd_test_show(g, 0);
            first = last = igd_frame_count(g);
        }
        uint64_t t = platform_time_us();
        draw(igd_test_buffer(g, to), g, row, n);
        uint32_t took = (uint32_t)(platform_time_us() - t);
        r.draw_us += took;
        if (took > r.draw_max) r.draw_max = took;
        if (flip) {
            t = platform_time_us();
            igd_test_show(g, to);
            igd_c3os_unlock();
            bool live = false;
            while (!live && platform_time_us() - t < IGD_FLIP_TIMEOUT_US) {
                task_sleep(1);
                if (!(g = igd_c3os_lock())) break;
                live = igd_test_live(g, to);
                if (live) {
                    uint32_t now = igd_frame_count(g);
                    if (now - last > 1) r.missed += now - last - 1;
                    last = now;
                }
                igd_c3os_unlock();
            }
            if (!live) { r.failed = true; break; }
            r.flip_us += platform_time_us() - t;
            shown = to;
        } else {
            last = igd_frame_count(g);
            igd_c3os_unlock();
            task_sleep(16);             /* not tied to the vertical blank, as the desktop's drawing is not */
        }
        r.frames++;
    }
    r.us = platform_time_us() - begin;
    r.hw_frames = last - first;
    return r;
}

static void report(const char *what, const struct run *r, bool flip)
{
    if (!r->frames) { printf("screenflip: %s: no frame\n", what); return; }
    uint32_t mhz = r->us ? (uint32_t)((uint64_t)r->hw_frames * 1000000000ull / r->us) : 0;
    printf("screenflip: %s: %u frames, refresh %u.%03u Hz\n", what, (unsigned)r->frames, (unsigned)(mhz / 1000),
           (unsigned)(mhz % 1000));
    printf("screenflip:   full screen written in %u us on average, %u us at most\n",
           (unsigned)(r->draw_us / r->frames), (unsigned)r->draw_max);
    if (flip)
        printf("screenflip:   flip seen %u us after it was asked for, on average; %u vertical blanks missed\n",
               (unsigned)(r->flip_us / r->frames), (unsigned)r->missed);
}

static int test(int seconds)
{
    struct igd *g = igd_c3os_lock();
    if (!g) { printf("screenflip: FAIL: the Intel display driver did not take the screen\n"); return 1; }
    size_t row_bytes = (size_t)g->width * 4;
    bool was_on = g->flip;
    int err = igd_c3os_flip(true);
    if (!err) err = igd_test_begin(g);
    igd_c3os_unlock();
    if (err) { printf("screenflip: FAIL: %s\n", igd_flip_strerror(err)); return 1; }

    uint32_t *row = kmalloc_owner(row_bytes, OWNER_KERNEL);
    struct run plain = { 0 }, flipped = { 0 };
    bool confirmed = true;
    if (row) {
        printf("screenflip: %d s without flips: the bars should be torn\n", seconds);
        plain = bars(row, seconds, false);
        printf("screenflip: %d s with flips: the bars should be whole\n", seconds);
        flipped = bars(row, seconds, true);
        kfree(row);
    }
    if ((g = igd_c3os_lock())) {
        if (!(confirmed = igd_test_end(g))) printf("screenflip: the display did not confirm the firmware's buffer\n");
        if (was_on) (void)igd_c3os_flip(true);
        else (void)igd_c3os_flip(false);
        igd_c3os_unlock();
    }
    if (!row) { printf("screenflip: FAIL: no memory\n"); return 1; }
    report("without flips", &plain, false);
    report("with flips", &flipped, true);
    bool ok = confirmed && !plain.failed && !flipped.failed && flipped.frames;
    printf("screenflip: %s\n", ok ? "PASS; the screen shows again what the desktop drew meanwhile" : "FAIL");
    return ok ? 0 : 1;
}

APP_DEFINE(screenflip, "[status|on|off|test [seconds]]", "Intel display: page flips, and a test of them", CMD_ROOT, 0)
{
    if (argc >= 2 && !strcmp(argv[1], "test")) {
        int seconds = argc > 2 ? atoi(argv[2]) : 10;
        if (seconds < 1 || seconds > 60) { printf("screenflip: 1 to 60 seconds\n"); return 2; }
        return test(seconds);
    }
    bool on = argc == 2 && !strcmp(argv[1], "on"), off = argc == 2 && !strcmp(argv[1], "off");
    if (argc > 1 && !on && !off && !(argc == 2 && !strcmp(argv[1], "status"))) {
        printf("usage: screenflip [status|on|off|test [seconds]]\n");
        return 2;
    }
    struct igd *g = igd_c3os_lock();
    if (!g) { printf("screenflip: the Intel display driver did not take the screen\n"); return 1; }
    int err = on || off ? igd_c3os_flip(on) : 0;
    bool flip = g->flip;
    uint32_t lost = g->lost_flips;
    igd_c3os_unlock();
    if (err) printf("screenflip: %s\n", igd_flip_strerror(err));
    printf("screenflip: page flips %s, %u lost since boot\n", flip ? "on" : "off", (unsigned)lost);
    if (flip && !igd_c3os_ages_used())
        printf("screenflip: the desktop does not ask for buffer ages yet: it still draws into the visible buffer\n");
    return err ? 1 : 0;
}
