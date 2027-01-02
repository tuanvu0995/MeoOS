/* guiperf: measurements of the display server. The compositor reports every frame it composes (two clock
 * reads and a few additions per frame, always on); the "guiperf" command prints what was collected.
 *
 *   guiperf reset     start a measurement
 *   guiperf           frames, frame times, pixels, key-to-screen times, CPU time per task and memory since the
 *                     last reset
 *   guiperf wins      the windows from back to front (position, size, title) - for the test tools
 *   guiperf frames    the last frames one by one (start time, duration, damage) - to check the pace of frames
 *
 * The output goes to the terminal that ran the command (the serial console), one "key=value" list per line
 * so that tools/guiperf.py can parse it. See docs/graphics/compositor-perf.md. */
#include "c3os.h"
#include "kernel.h"
#include "guiperf.h"
#include <string.h>

#define RING 1024
struct sample { uint32_t t_ms10; uint32_t dur_us; uint32_t damage_px; };   /* t in 1/10 ms since the reset */
static struct sample ring[RING];
static volatile uint32_t nframes, nwake;
static uint64_t sum_dur, sum_damage, sum_drawn, sum_fb;
static uint32_t min_dur, max_dur;
static uint64_t t_reset;
static uint64_t task_base[MAX_TASKS];
static uint32_t task_serial[MAX_TASKS];

void guiperf_frame(uint64_t start_us, uint32_t dur_us, uint32_t damage_px, uint32_t drawn_px, uint32_t fb_px)
{
    struct sample *s = &ring[nframes % RING];
    s->t_ms10 = (uint32_t)((start_us - t_reset) / 100);
    s->dur_us = dur_us;
    s->damage_px = damage_px;
    sum_dur += dur_us; sum_damage += damage_px; sum_drawn += drawn_px; sum_fb += fb_px;
    if (!nframes || dur_us < min_dur) min_dur = dur_us;
    if (dur_us > max_dur) max_dur = dur_us;
    nframes++;
}

static uint64_t part_us[GP_PARTS];
void guiperf_part(int part, uint32_t us) { part_us[part] += us; }
void guiperf_wakeup(void) { nwake++; }

#define KEYS 256
#define KEY_WINDOW_US 250000
static uint32_t key_first[KEYS], key_last[KEYS], nkeys, key_frames;    /* per key: to its first and to its last frame */
static uint64_t key_t, key_begin, key_end;

static void key_close(void)
{
    if (key_t && key_end) {
        key_first[nkeys % KEYS] = (uint32_t)(key_begin - key_t);
        key_last[nkeys++ % KEYS] = (uint32_t)(key_end - key_t);
    }
    key_t = key_begin = key_end = 0;
}
void guiperf_key(uint64_t now_us) { key_close(); key_t = now_us; }
void guiperf_shown(uint64_t now_us)
{
    if (!key_t || now_us - key_t > KEY_WINDOW_US) return;
    if (!key_begin) key_begin = now_us;
    key_end = now_us;
    key_frames++;
}

static void reset(void)
{
    irq_state_t f = arch_irq_save();
    nframes = 0; nwake = 0;
    sum_dur = sum_damage = sum_drawn = sum_fb = 0;
    min_dur = max_dur = 0;
    memset(part_us, 0, sizeof(part_us));
    nkeys = key_frames = 0; key_t = key_begin = key_end = 0;
    t_reset = platform_time_us();
    for (int i = 0; i < MAX_TASKS; i++) { task_base[i] = task_runtime_all(&tasks[i]); task_serial[i] = tasks[i].serial; }
    arch_irq_restore(f);
}

/* Percentile of the first n (at most RING) values of v[], stride bytes apart */
static uint32_t percentile(const void *v, size_t stride, uint32_t n, int pct)
{
    static uint32_t tmp[RING];
    if (!n) return 0;
    if (n > RING) n = RING;
    for (uint32_t i = 0; i < n; i++) tmp[i] = *(const uint32_t *)((const uint8_t *)v + i * stride);
    for (uint32_t i = 1; i < n; i++) {                      /* insertion sort: n <= 1024, only when asked */
        uint32_t v = tmp[i], j = i;
        while (j && tmp[j - 1] > v) { tmp[j] = tmp[j - 1]; j--; }
        tmp[j] = v;
    }
    uint32_t k = (uint32_t)((uint64_t)n * (unsigned)pct / 100);
    return tmp[k < n ? k : n - 1];
}

APP_STACK(guiperf, "[reset|frames|wins]", "display server measurements", 16384)
{
    if (argc > 1 && !strcmp(argv[1], "reset")) { reset(); printf("[guiperf] reset\n"); return 0; }
    uint32_t n = nframes;
    if (argc > 1 && !strcmp(argv[1], "frames")) {
        uint32_t first = n > RING ? n - RING : 0;
        for (uint32_t i = first; i < n; i++) {
            const struct sample *s = &ring[i % RING];
            printf("[guiperf] frame n=%u t_ms=%u.%u dur_us=%u damage_px=%u\n", (unsigned)i, (unsigned)(s->t_ms10 / 10),
                   (unsigned)(s->t_ms10 % 10), (unsigned)s->dur_us, (unsigned)s->damage_px);
        }
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "wins")) {
        struct gui_win w;
        for (int i = 0; gui_win_info(i, &w); i++)
            printf("[guiperf] win id=%d x=%d y=%d w=%d h=%d top=%d btn_x=%d btn_y=%d btn_step=%d chip_x=%d chip_y=%d min=%d max=%d title=%s\n",
                   w.id, w.x, w.y, w.w, w.h, w.top, w.btn_x, w.btn_y, w.btn_step, w.chip_x, w.chip_y, w.minimized, w.maxed, w.title);
        return 0;
    }
    uint64_t wall = platform_time_us() - t_reset;
    printf("[guiperf] wall_us=%u frames=%u wakeups=%u ft_min_us=%u ft_avg_us=%u ft_p95_us=%u ft_max_us=%u "
           "damage_px=%u drawn_px=%u fb_px=%u compose_us=%u\n",
           (unsigned)wall, (unsigned)n, (unsigned)nwake, (unsigned)min_dur, (unsigned)(n ? sum_dur / n : 0),
           (unsigned)percentile(&ring[0].dur_us, sizeof(ring[0]), n, 95), (unsigned)max_dur,
           (unsigned)(n ? sum_damage / n : 0), (unsigned)(n ? sum_drawn / n : 0), (unsigned)(n ? sum_fb / n : 0),
           (unsigned)sum_dur);
    printf("[guiperf] parts wallpaper_us=%u windows_us=%u bar_us=%u show_us=%u\n", (unsigned)part_us[GP_WALLPAPER],
           (unsigned)part_us[GP_WINDOWS], (unsigned)part_us[GP_BAR], (unsigned)part_us[GP_SHOW]);
    for (int i = 0; i < MAX_TASKS; i++) {
        const struct task *k = &tasks[i];
        if (k->state == T_FREE || k->state == T_NEW || k->state == T_ENDED) continue;
        uint64_t d = task_runtime_all(k) - (k->serial == task_serial[i] ? task_base[i] : 0);
        if (d) printf("[guiperf] task pid=%d name=%s cpu_us=%u\n", k->id, i ? k->name : "idle", (unsigned)d);
    }
    if (key_t && platform_time_us() - key_t > KEY_WINDOW_US) key_close();
    uint32_t nk = nkeys < KEYS ? nkeys : KEYS;
    printf("[guiperf] keys n=%u frames=%u first_med_us=%u first_p95_us=%u first_max_us=%u last_med_us=%u last_p95_us=%u last_max_us=%u\n",
           (unsigned)nk, (unsigned)key_frames,
           (unsigned)percentile(key_first, sizeof(key_first[0]), nk, 50), (unsigned)percentile(key_first, sizeof(key_first[0]), nk, 95),
           (unsigned)percentile(key_first, sizeof(key_first[0]), nk, 100),
           (unsigned)percentile(key_last, sizeof(key_last[0]), nk, 50), (unsigned)percentile(key_last, sizeof(key_last[0]), nk, 95),
           (unsigned)percentile(key_last, sizeof(key_last[0]), nk, 100));
    struct gui_mem m;
    gui_mem_stats(&m);
    size_t total, used, big;
    uint32_t blocks;
    heap_stats(&total, &used, &big, &blocks);
    printf("[guiperf] mem windows=%d window_bytes=%u scene_bytes=%u wallpaper_bytes=%u fb_bytes=%u cache_bytes=%u "
           "heap_used=%u heap_blocks=%u\n", m.windows, (unsigned)m.window_bytes, (unsigned)m.scene_bytes,
           (unsigned)m.wallpaper_bytes, (unsigned)m.fb_bytes, (unsigned)m.cache_bytes, (unsigned)used, (unsigned)blocks);
    return 0;
}
