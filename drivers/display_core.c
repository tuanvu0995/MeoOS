/* The display interface (include/display.h): backend selection, the rectangle copy every backend shares,
 * and the plain-framebuffer backend. No hardware access here, so the file also builds for the host-side
 * tests (tests/host/). */
#include <stddef.h>
#include <string.h>
#include "display.h"
#ifdef CONFIG_MODULES
#include "kmod.h"
#endif

/* Clip r to w x h; false if nothing is left */
static bool clip(struct display_rect *r, int w, int h)
{
    if (r->x0 < 0) r->x0 = 0;
    if (r->y0 < 0) r->y0 = 0;
    if (r->x1 > w) r->x1 = w;
    if (r->y1 > h) r->y1 = h;
    return r->x0 < r->x1 && r->y0 < r->y1;
}

void display_copy_rects(void *dst, int dst_pitch, const void *src, int src_pitch, int w, int h,
                        const struct display_rect *rects, int n)
{
    const struct display_rect full = { 0, 0, w, h };
    if (!rects || n <= 0) { rects = &full; n = 1; }
    for (int i = 0; i < n; i++) {
        struct display_rect r = rects[i];
        if (!clip(&r, w, h)) continue;
        const uint8_t *s = (const uint8_t *)src + (size_t)r.y0 * src_pitch + (size_t)r.x0 * 4;
        uint8_t *d = (uint8_t *)dst + (size_t)r.y0 * dst_pitch + (size_t)r.x0 * 4;
        for (int y = r.y0; y < r.y1; y++, s += src_pitch, d += dst_pitch) memcpy(d, s, (size_t)(r.x1 - r.x0) * 4);
    }
}

/* ---- plain framebuffer ---- */

static struct display fb_disp;
static struct display_fb_info fb_info;

/* Same as display_copy_rects but red and blue change places (the framebuffer is XBGR) */
static void copy_rects_swapped(const void *src, int src_pitch, const struct display_rect *rects, int n)
{
    const struct display_rect full = { 0, 0, fb_info.width, fb_info.height };
    if (!rects || n <= 0) { rects = &full; n = 1; }
    for (int i = 0; i < n; i++) {
        struct display_rect r = rects[i];
        if (!clip(&r, fb_info.width, fb_info.height)) continue;
        for (int y = r.y0; y < r.y1; y++) {
            const uint32_t *s = (const uint32_t *)((const uint8_t *)src + (size_t)y * src_pitch) + r.x0;
            uint32_t *d = (uint32_t *)((uint8_t *)fb_info.base + (size_t)y * fb_info.pitch) + r.x0;
            for (int x = r.x0; x < r.x1; x++, s++, d++)
                *d = (*s & 0xFF00FF00u) | (*s >> 16 & 0xFF) | (*s & 0xFF) << 16;
        }
    }
}

static void fb_present(const void *src, int src_pitch, const struct display_rect *rects, int n)
{
    if (src == fb_info.base) return;            /* the caller drew straight into the visible buffer */
    if (fb_info.format == DISPLAY_XBGR8888) copy_rects_swapped(src, src_pitch, rects, n);
    else display_copy_rects(fb_info.base, fb_info.pitch, src, src_pitch, fb_info.width, fb_info.height, rects, n);
}

const struct display *display_fb_open(const struct display_fb_info *fb, const char *name)
{
    if (!fb || !fb->base || fb->width <= 0 || fb->height <= 0 || fb->pitch < fb->width * 4 || (fb->pitch & 3)) return NULL;
    if (fb->format != DISPLAY_XRGB8888 && fb->format != DISPLAY_XBGR8888) return NULL;
    fb_info = *fb;
    memset(&fb_disp, 0, sizeof(fb_disp));
    fb_disp.name = name ? name : "framebuffer";
    fb_disp.mode.width = fb->width;
    fb_disp.mode.height = fb->height;
    fb_disp.mode.pitch = fb->pitch;
    fb_disp.mode.format = DISPLAY_XRGB8888;
    fb_disp.mode.front = fb->format == DISPLAY_XRGB8888 ? fb->base : NULL;
    fb_disp.present = fb_present;
    return &fb_disp;
}

/* ---- backend selection ---- */

__attribute__((weak)) const struct display *vgpu_display_open(int w, int h);
__attribute__((weak)) const struct display *ramfb_display_open(int w, int h);
__attribute__((weak)) const struct display *bootfb_display_open(void);
__attribute__((weak)) bool vgpu_device_present(void);
__attribute__((weak)) const struct display *platform_screen_gate(const struct display *d);

/* A platform whose boot console holds the screen puts itself between the desktop and the backend */
static const struct display *gated(const struct display *d)
{
    return d && platform_screen_gate ? platform_screen_gate(d) : d;
}

/* ---- the native driver ----
 * It can be a module that faults while the system runs. Its display is therefore handed out as a copy whose calls
 * come through here: once the driver is lost they do nothing and say what lets the display server go on. */
static struct {
    const struct display_native *driver;
    const struct display *disp;             /* what its open() gave */
    struct display shown;
    uint64_t last_us;                       /* the last time presented() told */
    void (*volatile wake)(void);            /* of the last caller that was told to wait */
    volatile bool lost;
} native;

/* The driver changes these two when it turns page flips on or off */
static void n_refresh(void)
{
    native.shown.caps = native.disp->caps;
    native.shown.mode.front = native.disp->mode.front;
}

static void n_present(const void *src, int src_pitch, const struct display_rect *rects, int n)
{
    if (!native.lost) native.disp->present(src, src_pitch, rects, n);
}
static bool n_try_present(const void *src, int src_pitch, const struct display_rect *rects, int n, void (*wake)(void))
{
    native.wake = wake;
    return native.lost || native.disp->try_present(src, src_pitch, rects, n, wake);
}
static uint32_t n_mark(void) { return native.lost ? 0 : native.disp->mark(); }
static bool n_presented(uint32_t mark, uint64_t *when_us, void (*wake)(void))
{
    native.wake = wake;
    if (native.lost) { *when_us = native.last_us; return true; }
    if (!native.disp->presented(mark, when_us, wake)) return false;
    native.last_us = *when_us;
    return true;
}
static uint32_t n_buffer_age(void) { return native.lost ? 0 : native.disp->buffer_age(); }
static void *n_draw_begin(uint32_t *age, void (*wake)(void))
{
    native.wake = wake;
    return native.lost ? NULL : native.disp->draw_begin(age, wake);
}
static void n_draw_end(void) { if (!native.lost) native.disp->draw_end(); }
static bool n_present_buffer(const void *buffer, const struct display_rect *rects, int n)
{
    return !native.lost && native.disp->present_buffer(buffer, rects, n);
}
/* A lost device may go on reading the buffer */
static bool n_release_buffer(void) { return !native.lost && native.disp->release_buffer(); }
static bool n_wait_vsync(uint32_t timeout_ms) { return !native.lost && native.disp->wait_vsync(timeout_ms); }
static bool n_cursor_set(const uint32_t *argb, int w, int h, int hx, int hy)
{
    return !native.lost && native.disp->cursor_set(argb, w, h, hx, hy);
}
static void n_cursor_move(int x, int y) { if (!native.lost) native.disp->cursor_move(x, y); }
static void n_cursor_hide(void) { if (!native.lost) native.disp->cursor_hide(); }

bool display_native_register(const struct display_native *driver)
{
    if (native.driver) return false;
#ifdef CONFIG_MODULES
    if (module_given_up(driver)) return false;      /* its start took too long: the display must not open it */
#endif
    native.driver = driver;
    return true;
}

static const struct display *native_open(void)
{
    if (!native.driver || native.lost) return NULL;
    const struct display *d = native.driver->open();
    if (!d) return NULL;
    native.disp = d;
    native.shown = *d;
    native.shown.present = n_present;
#define THROUGH(op) if (d->op) native.shown.op = n_##op
    THROUGH(try_present);
    THROUGH(mark);
    THROUGH(presented);
    THROUGH(buffer_age);
    THROUGH(draw_begin);
    THROUGH(draw_end);
    THROUGH(present_buffer);
    THROUGH(release_buffer);
    THROUGH(wait_vsync);
    THROUGH(cursor_set);
    THROUGH(cursor_move);
    THROUGH(cursor_hide);
#undef THROUGH
    return &native.shown;
}

bool display_native_flips(bool set, bool on, uint32_t *frames, uint32_t *lost)
{
    if (!native.disp || native.lost || !native.driver->flips) return false;
    bool ok = native.driver->flips(set, on, frames, lost);
    n_refresh();
    return ok;
}

int display_brightness(int percent)
{
    if (!native.disp || native.lost || !native.driver->brightness) return -1;
    return native.driver->brightness(percent);
}

bool display_native_is_lost(void) { return native.lost; }

void display_module_lost(const void *start, size_t size)
{
    uintptr_t at = (uintptr_t)native.driver, from = (uintptr_t)start;
    if (!native.driver || native.lost || at < from || at - from >= size) return;
    native.lost = true;
    void (*wake)(void) = native.wake;       /* the driver will not call it any more */
    if (wake) wake();
}

void display_restore_firmware(bool final)
{
    if (!native.driver || native.lost || !native.driver->restore) return;
    native.driver->restore(final);
    if (native.disp) n_refresh();           /* with page flips ended there is a visible buffer to draw in again */
}

const struct display *display_open(int want_w, int want_h)
{
    const struct display *d = gated(native_open());
    if (!d && vgpu_display_open) d = vgpu_display_open(want_w, want_h);
    if (!d && ramfb_display_open) d = ramfb_display_open(want_w, want_h);
    if (!d && bootfb_display_open) d = bootfb_display_open();
    return d;
}

const struct display *display_open_native(const struct display *early)
{
    const struct display *d = native_open();
    return d ? gated(d) : early;
}

const struct display *display_open_early(int want_w, int want_h)
{
    /* display_open() prefers virtio-gpu, which needs the scheduler: with such a device, wait for it */
    if (vgpu_device_present && vgpu_device_present()) return NULL;
    const struct display *d = NULL;
    if (ramfb_display_open) d = ramfb_display_open(want_w, want_h);
    if (!d && bootfb_display_open) d = bootfb_display_open();
    return d;
}
