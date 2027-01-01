/* The boot screen when a native driver takes over from the early display (gui/splash.c): nothing of the early
 * display may be used afterwards, and its screen-sized buffer goes back where it came from. The real splash.c is included so that its state can be reset. */
#include <stdlib.h>
#include "../../gui/splash.c"
#include "test.h"

#define W 320
#define H 200
#define PAD 16                              /* the native display's lines are longer than the early one's */

static int allocs, frees;
static size_t alloc_bytes;
/* the buffer is screen_alloc()'s memory: it may be pages of the pool, which kfree() cannot take back */
void kfree(void *p) { CHECK(!p); }
void *screen_alloc(size_t n) { allocs++; alloc_bytes = n; return calloc(1, n); }
void screen_free(void *p, size_t n) { if (p) { frees++; CHECK(n == alloc_bytes); } free(p); }
void kprintf(const char *fmt, ...) { }
int  klog_read(char *out, int max) { return 0; }
int  task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack_size, int prio, struct tty *tty) { return 0; }
void task_sleep(uint32_t ms) { }

/* drawing: every call fills its surface's first pixel, which is all the test looks at */
void gfx_surface_init(struct gfx_surface *s, uint32_t *px, int w, int h, int stride) { s->px = px; s->w = w; s->h = h; s->stride = stride; }
void gfx_fill(struct gfx_surface *s, int x, int y, int w, int h, uint32_t c) { if (!x && !y) s->px[0] = c; }
void gfx_rrect(struct gfx_surface *s, int x, int y, int w, int h, int r, uint32_t c) { }
void gfx_cells(struct gfx_surface *s, int x, int y, int w, int h, uint32_t c) { }
void gfx_clear(struct gfx_surface *s, uint32_t c) { s->px[0] = c; }
void gfx_set_scale(struct gfx_surface *s, int percent) { s->scale = percent; }
int  gfx_text(struct gfx_surface *s, int f, int x, int y, const char *t, uint32_t c) { return 0; }
int  gfx_text_n(struct gfx_surface *s, int f, int x, int y, const char *t, int n, uint32_t c) { return 0; }
int  gfx_text_width(int f, const char *t) { return 0; }
int  gfx_font_height(int f) { return 16; }

static uint32_t early_px[W * H], native_px[(W + PAD) * H];
static int early_presents, native_presents;
static void early_present(const void *src, int pitch, const struct display_rect *r, int n) { early_presents++; }
static void native_present(const void *src, int pitch, const struct display_rect *r, int n) { native_presents++; }
static struct display early_d, native_d;
static bool have_native;

const struct display *display_open_early(int w, int h) { return &early_d; }
const struct display *display_open(int w, int h) { return &early_d; }
const struct display *display_open_native(const struct display *early) { return have_native ? &native_d : early; }
static int restores;
static bool restore_gives_front;             /* the driver ends its page flips and has a visible buffer again */
void display_restore_firmware(bool final)
{
    CHECK(!final);
    restores++;
    if (restore_gives_front) native_d.mode.front = native_px;
}

static void boot(bool early_direct, bool native_direct, bool native)
{
    memset(&sp, 0, sizeof(sp));
    memset(native_px, 0, sizeof(native_px));
    early_presents = native_presents = allocs = frees = 0;
    early_d = (struct display){ .mode = { .width = W, .height = H, .pitch = W * 4, .front = early_direct ? early_px : NULL },
                                .present = early_present };
    native_d = (struct display){ .mode = { .width = W, .height = H, .pitch = (W + PAD) * 4,
                                           .front = native_direct ? native_px : NULL }, .present = native_present };
    have_native = native;
    splash_start();
    early_presents = 0;
    CHECK(splash_display() == (native ? &native_d : &early_d));
    splash_step(SPLASH_STORAGE);
}

int main(void)
{
    /* buffered early display, direct native one: the buffer goes, drawing lands in the new front */
    boot(false, true, true);
    CHECK(sp.buf == NULL && frees == 1);
    CHECK(sp.s.px == native_px && sp.s.stride == W + PAD);
    CHECK(native_px[0] == COL_BG);
    CHECK(native_presents == 0 && early_presents == 0);

    /* direct early display, buffered native one */
    boot(true, false, true);
    CHECK(sp.buf && sp.s.px == sp.buf && sp.s.stride == W);
    CHECK(native_presents == 2 && early_presents == 0);
    splash_finish();

    /* page flips, no visible buffer: a crash ends them first and draws the panic screen in the one it gets back */
    boot(false, false, true);
    restores = 0, restore_gives_front = true;
    CHECK(splash_panic("fault", "task", true) && restores == 1 && sp.s.px == native_px);

    /* both buffered */
    boot(false, false, true);
    CHECK(allocs == 2 && frees == 1 && native_presents == 2);
    splash_finish();

    /* no native driver: the early display and its buffer stay */
    boot(false, true, false);
    CHECK(sp.buf && allocs == 1 && frees == 0);
    splash_finish();
    CHECK(sp.buf == NULL && frees == 1);

    /* a question after the hand-over takes a buffer again and gives it back */
    CHECK(splash_prompt_show("Title", NULL, 0, 5, true));
    CHECK(sp.buf && allocs == 2);
    splash_prompt_end();
    CHECK(sp.buf == NULL && frees == 2);

    return test_end("splash_test");
}
