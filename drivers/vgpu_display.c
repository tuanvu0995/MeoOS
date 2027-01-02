/* The display backend for virtio-gpu (include/display.h; docs/graphics/virtio-gpu.md): one 2D resource of screen size on
 * scanout 0, backed by a buffer in guest memory. The pointer is the device's hardware cursor.
 *
 * The display server never waits for the device: it uses try_present(), which does nothing while a transfer reads
 * the backing. present() (the boot screen, the self test) lets a running transfer finish first. present() copies the rectangles into the backing buffer and
 * notes them; the task "scanout" has the device transfer them into its resource and flush them. What arrives
 * while it is busy is merged into a short list, so there is no queue that can fill up. cursor_move() likewise
 * only notes the position. Nothing runs while nothing changes.
 *
 * present_buffer() makes another memory the backing of the screen's resource, so that a frame composed on the
 * GPU reaches the screen without a copy (docs/graphics/gpu-compositor.md). 'screen' guards which memory that is, for
 * the scanout task and for the caller.
 *
 * Works with and without 3D: only 2D commands are used. */
#include "kernel.h"
#include "ksync.h"
#include "pci.h"
#include "composer.h"
#include "display.h"
#include "page.h"
#include "vgpu.h"
#include "vgpu_core.h"

#define CMD_RESOURCE_CREATE_2D  0x0101
#define CMD_RESOURCE_UNREF      0x0102
#define CMD_SET_SCANOUT         0x0103
#define CMD_RESOURCE_FLUSH      0x0104
#define CMD_TRANSFER_TO_HOST_2D 0x0105
#define CMD_ATTACH_BACKING      0x0106
#define CMD_DETACH_BACKING      0x0107
#define CMD_UPDATE_CURSOR       0x0300
#define CMD_MOVE_CURSOR         0x0301

#define FORMAT_BGRA             1       /* bytes B, G, R, A: 0xAARRGGBB words */
#define FORMAT_BGRX             2       /* bytes B, G, R, X: 0xXXRRGGBB words */
#define CURSOR_SIZE             64      /* the only cursor resource size the device takes */
#define CURSOR_SLOTS            8       /* cursor commands in flight */
#define CURSOR_TIMEOUT_US       100000u
#define PENDING                 16      /* rectangles not yet flushed; more are merged into one */
#define RETRY_MS                100     /* after a dropped cursor command or a refused frame */
#define FLUSH_RETRIES           3       /* refused frames in a row before the next change is waited for */

struct rect { uint32_t x, y, width, height; };
struct cmd_create_2d { struct vgpu_hdr h; uint32_t res_id, format, width, height; };
struct cmd_backing { struct vgpu_hdr h; uint32_t res_id, nr_entries; uint64_t addr; uint32_t length, pad; };
struct cmd_scanout { struct vgpu_hdr h; struct rect r; uint32_t scanout_id, res_id; };
struct cmd_transfer { struct vgpu_hdr h; struct rect r; uint64_t offset; uint32_t res_id, pad; };
struct cmd_flush { struct vgpu_hdr h; struct rect r; uint32_t res_id, pad; };
struct cmd_unref { struct vgpu_hdr h; uint32_t res_id, pad; };
struct cmd_cursor { struct vgpu_hdr h; uint32_t scanout_id, x, y, pad0, res_id, hot_x, hot_y, pad1; };
_Static_assert(sizeof(struct cmd_cursor) == 56, "virtio-gpu cursor command");

static struct {
    struct display disp;
    uint32_t res, *px;                  /* the screen's resource and present()'s memory */
    struct rmutex screen;
    const void *backing;                /* what the resource is backed by now; NULL: nothing */
    uint32_t cursor_res, *cursor_px;
    /* handed from the display server to the scanout task, under 'lock'; 'work' wakes the task */
    sem_t lock, work;
    sem_t pixels;                       /* px: held while present() writes it and while the device reads it */
    struct display_rect pend[PENDING];
    int npend;
    uint32_t queued, out;               /* present() calls, and how many of them the screen has been flushed */
    uint64_t out_us;                    /* when */
    void (*wake)(void);                 /* presented() asked to be told once 'wake_mark' is out */
    void (*wake_free)(void);            /* try_present() found 'pixels' taken */
    uint64_t reading_us;                /* since when the device has been reading px, 0: it is not */
    uint32_t wake_mark;
    int cx, cy, hot_x, hot_y;
    bool cursor_shown, cursor_moved, cursor_new;    /* wanted; position or image changed */
    bool cursor_on;                                 /* what the device was last told (scanout task only) */
    struct cmd_cursor *slot;            /* CURSOR_SLOTS command buffers */
    bool busy[CURSOR_SLOTS];
} g;

static int unref(uint32_t res)
{
    struct cmd_unref *c = vgpu_cmd_begin(CMD_RESOURCE_UNREF, 0, sizeof(*c));
    c->res_id = res;
    return vgpu_cmd_finish(c, sizeof(*c));
}

/* A 2D resource with 'backing' behind it. On an error no resource is left, and the backing may be freed unless
 * the error is -1: a device that did not answer may still take it. */
static int create(uint32_t res, uint32_t format, int w, int h, const void *backing, uint32_t bytes)
{
    struct cmd_create_2d *c = vgpu_cmd_begin(CMD_RESOURCE_CREATE_2D, 0, sizeof(*c));
    c->res_id = res;
    c->format = format;
    c->width = (uint32_t)w;
    c->height = (uint32_t)h;
    int r = vgpu_cmd_finish(c, sizeof(*c));
    if (r) return r;
    struct cmd_backing *b = vgpu_cmd_begin(CMD_ATTACH_BACKING, 0, sizeof(*b));
    b->res_id = res;
    b->nr_entries = 1;
    b->addr = virt_to_phys(backing);           /* contiguous (dma_alloc, screen_alloc) */
    b->length = bytes;
    r = vgpu_cmd_finish(b, sizeof(*b));
    if (r) unref(res);
    return r;
}

/* Guest memory to the resource: the rectangle r of an image of 'pitch' bytes per row */
static int transfer(uint32_t res, struct rect r, uint32_t pitch)
{
    struct cmd_transfer *c = vgpu_cmd_begin(CMD_TRANSFER_TO_HOST_2D, 0, sizeof(*c));
    c->r = r;
    c->offset = (uint64_t)r.y * pitch + (uint64_t)r.x * 4;
    c->res_id = res;
    return vgpu_cmd_finish(c, sizeof(*c));
}

/* Back the screen's resource with 'memory'. The caller holds g.screen. False: the device refused or did not
 * answer; g.backing then says what it may still read. */
static bool back_with(const void *memory)
{
    if (g.backing == memory) return true;
    if (g.backing) {
        struct cmd_unref *d = vgpu_cmd_begin(CMD_DETACH_BACKING, 0, sizeof(*d));
        d->res_id = g.res;
        if (vgpu_cmd_finish(d, sizeof(*d))) return false;
        g.backing = NULL;
    }
    struct cmd_backing *b = vgpu_cmd_begin(CMD_ATTACH_BACKING, 0, sizeof(*b));
    b->res_id = g.res;
    b->nr_entries = 1;
    b->addr = virt_to_phys(memory);
    b->length = (uint32_t)g.disp.mode.pitch * (uint32_t)g.disp.mode.height;
    if (vgpu_cmd_finish(b, sizeof(*b))) return false;
    g.backing = memory;
    return true;
}

static uint32_t area(struct display_rect r) { return (uint32_t)(r.x1 - r.x0) * (uint32_t)(r.y1 - r.y0); }

static struct display_rect join(struct display_rect a, struct display_rect b)
{
    return (struct display_rect){ a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0,
                                  a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1 };
}

/* Add to the pending list, joining rectangles where that adds no pixels. The caller holds g.lock. */
static void pend_add(struct display_rect r)
{
    for (int i = 0; i < g.npend; i++) {
        struct display_rect u = join(r, g.pend[i]);
        if (area(u) > area(r) + area(g.pend[i])) continue;
        r = u;
        g.pend[i] = g.pend[--g.npend];
        i = -1;                                             /* the bigger one may now join others */
    }
    if (g.npend == PENDING) {
        for (int i = 0; i < g.npend; i++) r = join(r, g.pend[i]);
        g.npend = 0;
    }
    g.pend[g.npend++] = r;
}

#define PIXELS_WAIT_MS 100          /* far longer than a transfer takes */
#define PIXELS_STUCK_US 500000      /* a device that reads for this long has stopped answering */

/* Copy into the backing and hand the rectangles to the scanout task. The caller sees to 'pixels': a copy under a
 * transfer would give the screen half of one frame and half of the next. */
static void copy_and_queue(const void *src, int src_pitch, const struct display_rect *rects, int n)
{
    const struct display_rect full = { 0, 0, g.disp.mode.width, g.disp.mode.height };
    if (!rects || n <= 0) { rects = &full; n = 1; }
    display_copy_rects(g.px, g.disp.mode.pitch, src, src_pitch, full.x1, full.y1, rects, n);
    __sync_synchronize();
    sem_wait(&g.lock);
    bool any = false;
    for (int i = 0; i < n; i++) {
        struct display_rect c = rects[i];
        if (c.x0 < 0) c.x0 = 0;
        if (c.y0 < 0) c.y0 = 0;
        if (c.x1 > full.x1) c.x1 = full.x1;
        if (c.y1 > full.y1) c.y1 = full.y1;
        if (c.x0 < c.x1 && c.y0 < c.y1) { pend_add(c); any = true; }
    }
    if (any) g.queued++;
    sem_post(&g.lock);
    sem_post(&g.work);
}

static void present(const void *src, int src_pitch, const struct display_rect *rects, int n)
{
    bool held = sem_wait_timeout(&g.pixels, PIXELS_WAIT_MS);      /* not for the server loop: it uses try_present() */
    copy_and_queue(src, src_pitch, rects, n);
    if (held) sem_post(&g.pixels);
}

static bool try_present(const void *src, int src_pitch, const struct display_rect *rects, int n, void (*wake)(void))
{
    bool held = sem_take(&g.pixels, 0);
    if (!held) {
        sem_wait(&g.lock);
        bool stuck = g.reading_us && platform_time_us() - g.reading_us > PIXELS_STUCK_US;
        if (!stuck) g.wake_free = wake;
        sem_post(&g.lock);
        if (!stuck) return false;           /* the caller asks again, woken or on its next turn */
    }
    copy_and_queue(src, src_pitch, rects, n);
    if (held) sem_post(&g.pixels);
    return true;
}

/* ---- is a frame out? ---- */

static uint32_t mark(void)
{
    sem_wait(&g.lock);
    uint32_t m = g.queued;
    sem_post(&g.lock);
    return m;
}

static bool presented(uint32_t m, uint64_t *when_us, void (*wake)(void))
{
    sem_wait(&g.lock);
    bool out = (int32_t)(g.out - m) >= 0;
    if (out) *when_us = g.out_us;
    else { g.wake = wake; g.wake_mark = m; }
    sem_post(&g.lock);
    return out;
}

/* ---- cursor ---- */

/* Queue one cursor command; the device consumes them in its own time. All slots busy: wait a little, then
 * return false (not sent). */
static bool cursor_send(uint32_t type, uint32_t res_id, int x, int y, int hot_x, int hot_y)
{
    struct virtq *q = vgpu_cursor_queue();
    if (!q) return true;                    /* a device given up: nothing to repeat */
    uint64_t t0 = platform_time_us();
    for (;;) {
        uint32_t id;
        while (virtq_take(q, &id, NULL)) if (id < CURSOR_SLOTS) g.busy[id] = false;
        for (unsigned i = 0; i < CURSOR_SLOTS; i++) {
            if (g.busy[i]) continue;
            struct cmd_cursor *c = &g.slot[i];
            memset(c, 0, sizeof(*c));
            c->h.type = type;
            c->x = (uint32_t)x;
            c->y = (uint32_t)y;
            c->res_id = res_id;                 /* 0 hides the cursor, also in a move */
            c->hot_x = (uint32_t)hot_x;
            c->hot_y = (uint32_t)hot_y;
            q->desc[i] = (struct vq_desc){ virt_to_phys(c), sizeof(*c), 0, 0 };
            g.busy[i] = true;
            virtq_add(q, (uint16_t)i);
            virtq_kick(q);
            return true;
        }
        if (platform_time_us() - t0 > CURSOR_TIMEOUT_US) return false;
        task_sleep(1);
    }
}

/* Scanout task: tell the device where the cursor is now, if that changed. False: try again, the device did
 * not take it (a lost image upload would leave the pointer invisible). */
static bool cursor_update(void)
{
    sem_wait(&g.lock);
    bool moved = g.cursor_moved, fresh = g.cursor_new, shown = g.cursor_shown;
    int x = g.cx, y = g.cy, hx = g.hot_x, hy = g.hot_y;
    g.cursor_moved = g.cursor_new = false;
    sem_post(&g.lock);
    if (!moved && !fresh) return true;
    if (!cursor_send(shown && g.cursor_on && !fresh ? CMD_MOVE_CURSOR : CMD_UPDATE_CURSOR,
                     shown ? g.cursor_res : 0, x, y, hx, hy)) {
        sem_wait(&g.lock);
        g.cursor_moved |= moved;
        g.cursor_new |= fresh;
        sem_post(&g.lock);
        return false;
    }
    g.cursor_on = shown;
    return true;
}

static void unlock_and_wake(void)
{
    sem_post(&g.lock);
    sem_post(&g.work);
}

static bool cursor_set(const uint32_t *argb, int w, int h, int hot_x, int hot_y)
{
    if (w <= 0 || h <= 0 || w > CURSOR_SIZE || h > CURSOR_SIZE) return false;
    memset(g.cursor_px, 0, CURSOR_SIZE * CURSOR_SIZE * 4);
    for (int y = 0; y < h; y++) memcpy(&g.cursor_px[y * CURSOR_SIZE], &argb[y * w], (size_t)w * 4);
    __sync_synchronize();
    if (transfer(g.cursor_res, (struct rect){ 0, 0, CURSOR_SIZE, CURSOR_SIZE }, CURSOR_SIZE * 4)) return false;
    sem_wait(&g.lock);
    g.hot_x = hot_x;
    g.hot_y = hot_y;
    g.cursor_new = true;
    unlock_and_wake();
    return true;
}

static void cursor_move(int x, int y)
{
    sem_wait(&g.lock);
    g.cx = x < 0 ? 0 : x;
    g.cy = y < 0 ? 0 : y;
    g.cursor_shown = g.cursor_moved = true;
    unlock_and_wake();
}

static void cursor_hide(void)
{
    sem_wait(&g.lock);
    g.cursor_shown = false;
    g.cursor_moved = true;
    unlock_and_wake();
}

/* ---- the scanout task ---- */

/* Transfer all, then flush all: a frame of several rectangles reaches the screen as close together as it can */
static bool flush(const struct display_rect *list, int n)
{
    struct rect r[PENDING];
    /* The device reads the backing only while a transfer is answered. 'pixels' is held over all of them, so that
     * a frame of several rectangles is of one present(). Nobody waits for a silent device that keeps the lock.
     * A buffer of present_buffer() takes no lock: present() does not write it, and its caller, the composer,
     * holds a lock the display server waits for. */
    bool ok = true, own = g.backing == g.px;
    if (own) {
        sem_wait(&g.pixels);
        sem_wait(&g.lock);
        g.reading_us = platform_time_us();
        sem_post(&g.lock);
    }
    for (int i = 0; i < n && ok; i++) {
        r[i] = (struct rect){ (uint32_t)list[i].x0, (uint32_t)list[i].y0,
                              (uint32_t)(list[i].x1 - list[i].x0), (uint32_t)(list[i].y1 - list[i].y0) };
        ok = !transfer(g.res, r[i], (uint32_t)g.disp.mode.pitch);
    }
    if (own) {
        sem_wait(&g.lock);
        g.reading_us = 0;
        sem_post(&g.lock);
        sem_post(&g.pixels);
        sem_wait(&g.lock);
        void (*wake)(void) = g.wake_free;
        g.wake_free = NULL;
        sem_post(&g.lock);
        if (wake) wake();
    }
    if (!ok) return false;
    /* One flush for all of them: a host may redraw its whole window for each (QEMU's Cocoa display with GL
     * reads the full frame back), which at Full HD is several milliseconds a time */
    struct display_rect all = list[0];
    for (int i = 1; i < n; i++) all = join(all, list[i]);
    struct cmd_flush *f = vgpu_cmd_begin(CMD_RESOURCE_FLUSH, 0, sizeof(*f));
    f->r = (struct rect){ (uint32_t)all.x0, (uint32_t)all.y0, (uint32_t)(all.x1 - all.x0), (uint32_t)(all.y1 - all.y0) };
    f->res_id = g.res;
    if (vgpu_cmd_finish(f, sizeof(*f))) return false;
    return true;
}

static void scanout_task(void *arg)
{
    struct display_rect list[PENDING];
    bool cursor_done = true;
    int refused = 0;                            /* frames in a row, counted up to FLUSH_RETRIES + 1 */
    bool stale = false;                         /* a refused frame: the screen needs all of the backing again */
    bool shown = false;
    for (;;) {
        if (cursor_done && (!refused || refused > FLUSH_RETRIES)) sem_wait(&g.work);
        else sem_wait_timeout(&g.work, RETRY_MS);
        cursor_done = cursor_update();          /* first: a pointer that lags is what the user notices */
        sem_wait(&g.lock);
        /* Repeated by itself a few times, then with the next change, until the whole screen got through */
        if (stale && (g.npend || refused <= FLUSH_RETRIES))
            pend_add((struct display_rect){ 0, 0, g.disp.mode.width, g.disp.mode.height });
        int n = g.npend;
        uint32_t upto = g.queued;               /* what this flush makes visible */
        memcpy(list, g.pend, (size_t)n * sizeof(list[0]));
        g.npend = 0;
        sem_post(&g.lock);
        if (!n) continue;
        rmutex_lock(&g.screen);
        stale = !back_with(g.px) || !flush(list, n);
        rmutex_unlock(&g.screen);
        if (stale) {
            if (refused <= FLUSH_RETRIES) refused++;
        } else {
            refused = 0;
            void (*wake)(void) = NULL;
            sem_wait(&g.lock);
            g.out = upto;
            g.out_us = platform_time_us();
            if (g.wake && (int32_t)(upto - g.wake_mark) >= 0) { wake = g.wake; g.wake = NULL; }
            sem_post(&g.lock);
            if (wake) wake();
            if (!shown) vgpu_wait_forever();    /* the first frame is on the screen: it depends on the device now */
            shown = true;
        }
    }
}

static bool present_buffer(const void *buffer, const struct display_rect *rects, int n)
{
    const struct display_rect full = { 0, 0, g.disp.mode.width, g.disp.mode.height };
    struct display_rect list[PENDING];
    if (!rects || n <= 0 || n > PENDING) { rects = &full; n = 1; }
    int m = 0;
    for (int i = 0; i < n; i++) {
        struct display_rect c = rects[i];
        if (c.x0 < 0) c.x0 = 0;
        if (c.y0 < 0) c.y0 = 0;
        if (c.x1 > full.x1) c.x1 = full.x1;
        if (c.y1 > full.y1) c.y1 = full.y1;
        if (c.x0 < c.x1 && c.y0 < c.y1) list[m++] = c;
    }
    __sync_synchronize();
    rmutex_lock(&g.screen);
    bool ok = back_with(buffer) && flush(list, m);
    rmutex_unlock(&g.screen);
    return ok;
}

static bool release_buffer(void)
{
    rmutex_lock(&g.screen);
    bool ok = back_with(g.px);
    rmutex_unlock(&g.screen);
    return ok;
}

#ifdef C3_TESTS
/* gui/frame_gtest.c: as if a transfer took long. False: this is not the screen. */
bool vgpu_test_hold_pixels(bool on)
{
    if (!g.disp.try_present) return false;
    if (on) {
        sem_wait(&g.pixels);
        sem_wait(&g.lock);
        g.reading_us = platform_time_us();
        sem_post(&g.lock);
    } else {
        sem_wait(&g.lock);
        g.reading_us = 0;
        sem_post(&g.lock);
        sem_post(&g.pixels);
    }
    return true;
}
#endif

/* The hardware cursor is optional: without it the display server draws the pointer */
static void cursor_open(void)
{
    if (!vgpu_cursor_queue()) return;
    uint32_t bytes = CURSOR_SIZE * CURSOR_SIZE * 4;
    g.cursor_px = dma_alloc(bytes, VGPU_PAGE, 0, NULL);
    g.slot = dma_alloc(CURSOR_SLOTS * sizeof(*g.slot), 16, 0, NULL);
    g.cursor_res = vgpu_new_resource_id();
    int r = !g.cursor_px || !g.slot ? -3 : create(g.cursor_res, FORMAT_BGRA, CURSOR_SIZE, CURSOR_SIZE, g.cursor_px, bytes);
    if (r) {
        if (r != -1) dma_free(g.cursor_px);
        dma_free(g.slot);                   /* no command was queued from it */
        return;
    }
    g.disp.caps |= DISPLAY_CAP_HW_CURSOR;
    g.disp.cursor_set = cursor_set;
    g.disp.cursor_move = cursor_move;
    g.disp.cursor_hide = cursor_hide;
}

/* NULL (no device, or it refuses): display_open() goes on to the next backend */
const struct display *vgpu_display_open(int w, int h)
{
    if (w <= 0 || h <= 0 || !vgpu_probe()) return NULL;
    uint32_t bytes = (uint32_t)w * (uint32_t)h * 4;
    g.px = screen_alloc(bytes);
    if (!g.px) return NULL;
    g.res = vgpu_new_resource_id();
    int r = create(g.res, FORMAT_BGRX, w, h, g.px, bytes);
    if (r) {
        if (r != -1) screen_free(g.px, bytes);
        return NULL;
    }
    struct cmd_scanout *s = vgpu_cmd_begin(CMD_SET_SCANOUT, 0, sizeof(*s));
    s->r = (struct rect){ 0, 0, (uint32_t)w, (uint32_t)h };
    s->res_id = g.res;
    if (vgpu_cmd_finish(s, sizeof(*s))) goto fail;
    sem_init(&g.lock, 1);
    sem_init(&g.work, 0);
    sem_init(&g.pixels, 1);
    rmutex_init(&g.screen);
    g.backing = g.px;                           /* create() attached it */
    cursor_open();
    if (!vgpu_probe()) return NULL;             /* given up over the cursor: another backend; nothing is freed */
    int task = task_create("scanout", scanout_task, NULL, 4096, 3, NULL);
    if (task < 0) goto fail;
    task_mark_essential(task);                  /* without it the screen stands still */
    g.disp.name = "virtio-gpu";
    g.disp.mode = (struct display_mode){ .width = w, .height = h, .pitch = w * 4, .format = DISPLAY_XRGB8888 };
    g.disp.present = present;
    g.disp.try_present = try_present;
    g.disp.mark = mark;
    g.disp.presented = presented;
    g.disp.present_buffer = present_buffer;
    g.disp.release_buffer = release_buffer;
    g.disp.caps |= DISPLAY_CAP_ASYNC;
    return &g.disp;
fail:
    if (!unref(g.res)) screen_free(g.px, bytes);          /* the backing is freed only when the resource is gone */
    return NULL;
}

/* ---- self test (vgpu_test.c): does the screen's resource hold what present_buffer() was given? ---- */
#define CMD_TRANSFER_FROM_HOST_3D 0x0206

struct cmd_from_host { struct vgpu_hdr h; uint32_t x, y, z, w, h_, d; uint64_t offset; uint32_t res_id, level, stride, layer; };

/* Read the screen's resource into 'back'. The backing is what it was, afterwards. */
static bool read_screen(uint32_t *back)
{
    uint32_t w = (uint32_t)g.disp.mode.width, h = (uint32_t)g.disp.mode.height;
    rmutex_lock(&g.screen);
    const void *was = g.backing;
    bool ok = back_with(back);
    if (ok) {
        struct cmd_from_host *c = vgpu_cmd_begin(CMD_TRANSFER_FROM_HOST_3D, 0, sizeof(*c));
        c->w = w; c->h_ = h; c->d = 1; c->res_id = g.res; c->stride = w * 4;
        ok = !vgpu_cmd_finish(c, sizeof(*c));
    }
    ok = back_with(was) && ok;
    rmutex_unlock(&g.screen);
    __sync_synchronize();
    return ok;
}

static bool same_pixels(const uint32_t *a, const uint32_t *b)
{
    uint32_t n = (uint32_t)g.disp.mode.width * (uint32_t)g.disp.mode.height;
    for (uint32_t i = 0; i < n; i++)
        if ((a[i] & 0xffffff) != (b[i] & 0xffffff)) return false;
    return true;
}

int vgpu_display_matches(const uint32_t *image)
{
    if (!g.disp.present_buffer || !vgpu_info()) return -1;
    size_t bytes = (size_t)g.disp.mode.pitch * (size_t)g.disp.mode.height;
    uint32_t *back = screen_alloc(bytes);
    if (!back) return -1;
    int r = read_screen(back) ? same_pixels(image, back) : -1;
    screen_free(back, bytes);
    return r;
}

int vgpu_display_read(uint32_t *out)
{
    return g.disp.present_buffer && vgpu_info() && read_screen(out) ? 0 : -1;
}

int vgpu_display_selftest(uint32_t *buffer, uint32_t *back)
{
    if (!g.disp.present_buffer) return 1;                   /* the screen is not on this device */
    uint32_t w = (uint32_t)g.disp.mode.width, h = (uint32_t)g.disp.mode.height;
    for (uint32_t i = 0; i < w * h; i++) buffer[i] = (i * 2654435761u) >> 8;
    bool ok = present_buffer(buffer, NULL, 0) && read_screen(back) && same_pixels(buffer, back);
    bool released = release_buffer();
    const struct display_rect all = { 0, 0, (int)w, (int)h };
    present(g.px, g.disp.mode.pitch, &all, 1);              /* the screen as it was */
    return ok && released ? 0 : -1;
}

uint32_t vgpu_display_bytes(void) { return g.disp.present_buffer ? (uint32_t)g.disp.mode.pitch * (uint32_t)g.disp.mode.height : 0; }
