/* gui/gpuwin.c: what an app may say about its GPU buffers, when a frame becomes the picture, and the copy for the
 * CPU path, pixel by pixel against a plain one. */
#include <stdint.h>
#include <string.h>
#include "gpuwin.h"
#include "test.h"

#define PAGE 4096
#define PAGES 64
#define BW 300
#define BH 90
#define STRIDE 1216             /* rows that cross pages */
#define OFFSET 8204
#define SW 340
#define SH 120

/* The buffers: pages in the reverse order. One reference each belongs to the window. */
struct gpu_bo { int refs; };
static struct gpu_bo bo[6];
static uint8_t store[PAGES][PAGE];
static uint64_t outside;
const void *gpu_bo_page(struct gpu_bo *b, uint64_t off)
{
    (void)b;
    if (off % PAGE || off / PAGE >= PAGES) { outside++; return 0; }
    return store[PAGES - 1 - off / PAGE];
}
void gpu_bo_put_later(struct gpu_bo *b) { b->refs--; }

struct gpu_sync { int refs, done; };
int gpu_sync_done(const struct gpu_sync *s) { return s->done; }
void gpu_sync_put(struct gpu_sync *s) { s->refs--; }

static uint32_t pixel(int x, int y)
{
    uint64_t at = OFFSET + (uint64_t)y * STRIDE + (uint64_t)x * 4;
    uint32_t v;
    memcpy(&v, store[PAGES - 1 - at / PAGE] + at % PAGE, 4);
    return v;
}

static uint32_t seed = 1;
static int roll(int n) { seed = seed * 1103515245u + 12345u; return (int)((seed >> 16) % (uint32_t)n); }

static int attach(struct gpuwin *g, int i)
{
    bo[i].refs = 1;
    return gpuwin_attach(g, &(struct gpuwin_buf){ .bo = &bo[i], .offset = OFFSET, .w = BW, .h = BH, .stride = STRIDE / 4 });
}

static void test_fits(void)
{
    CHECK(gpuwin_fits(64 * 10, 0, 16, 10, 64));
    CHECK(!gpuwin_fits(64 * 10 - 1, 0, 16, 10, 64));
    CHECK(!gpuwin_fits(64 * 10, 4, 16, 10, 64));
    CHECK(gpuwin_fits(64 * 10 + 4, 4, 16, 10, 64));
    CHECK(!gpuwin_fits(1 << 20, 2, 16, 10, 64));                /* not at a pixel */
    CHECK(!gpuwin_fits(1 << 20, 0, 17, 10, 64));                /* a row longer than the stride */
    CHECK(!gpuwin_fits(1 << 20, 0, 16, 10, 68));
    CHECK(!gpuwin_fits(1 << 20, 0, 16, 10, -64));
    CHECK(!gpuwin_fits(1 << 20, 0, 0, 10, 64));
    CHECK(!gpuwin_fits(1 << 20, 0, 16, -1, 64));
    CHECK(!gpuwin_fits(1 << 20, ~0ull - 3, 16, 10, 64));
    CHECK(!gpuwin_fits(~0ull, 0, 0x7fffffff, 1, 64));
    CHECK(!gpuwin_fits(~0ull, 0, 16, 1, 0x7fffffc0));
}

static void test_slots(void)
{
    struct gpuwin g;
    gpuwin_init(&g);
    CHECK(!gpuwin_any(&g) && !gpuwin_waits(&g) && !gpuwin_front(&g));
    for (int i = 0; i < WIN_GPU_SLOTS; i++) CHECK(attach(&g, i) == i);
    CHECK(attach(&g, 4) == -1 && bo[4].refs == 1);              /* not taken: still the caller's */
    uint32_t id = g.buf[1].id;
    CHECK(id >= WIN_GPU_ID_FIRST);
    gpuwin_detach(&g, 1);
    CHECK(bo[1].refs == 0 && !g.buf[1].bo);
    CHECK(attach(&g, 5) == 1 && g.buf[1].id != id);
    gpuwin_detach(&g, -1);
    CHECK(!gpuwin_any(&g));
    for (int i = 0; i < 6; i++) CHECK(bo[i].refs == (i == 4));
}

static void test_may_present(void)
{
    struct gpuwin g;
    gpuwin_init(&g);
    attach(&g, 0);
    struct win_gpu_frame f = { .slot = 0, .x = SW - BW, .y = SH - BH };
    CHECK(gpuwin_may_present(&g, &f, SW, SH));
    CHECK(!gpuwin_may_present(&g, &f, SW - 1, SH));
    CHECK(!gpuwin_may_present(&g, &f, SW, SH - 1));
    CHECK(!gpuwin_may_present(&g, &f, BW - 1, SH));
    static const int bad[] = { -1, 0x7fffffff, -0x7fffffff - 1 };
    for (int i = 0; i < 3; i++) {
        f = (struct win_gpu_frame){ .slot = 0, .x = bad[i] };
        CHECK(!gpuwin_may_present(&g, &f, SW, SH));
        f = (struct win_gpu_frame){ .slot = 0, .y = bad[i] };
        CHECK(!gpuwin_may_present(&g, &f, SW, SH));
        f = (struct win_gpu_frame){ .slot = bad[i] };
        CHECK(!gpuwin_may_present(&g, &f, SW, SH));
    }
    f = (struct win_gpu_frame){ .slot = 1 };                    /* an empty slot */
    CHECK(!gpuwin_may_present(&g, &f, SW, SH));
    f = (struct win_gpu_frame){ .slot = 0, .ncover = WIN_GPU_COVERS + 1 };
    CHECK(!gpuwin_may_present(&g, &f, SW, SH));
    gpuwin_detach(&g, -1);
}

static bool same(struct display_rect r, int x0, int y0, int x1, int y1)
{
    return r.x0 == x0 && r.y0 == y0 && r.x1 == x1 && r.y1 == y1;
}

static void test_frames(void)
{
    struct gpuwin g;
    struct display_rect r;
    gpuwin_init(&g);
    attach(&g, 0);
    attach(&g, 1);
    CHECK(gpuwin_collect(&g, &r) == GPUWIN_IDLE);

    struct gpu_sync s = { 1, 0 };
    struct win_gpu_frame f = { .slot = 0, .x = 10, .y = 20, .changed = { 1, 2, 3, 4 } };
    gpuwin_present(&g, &f, &s);
    CHECK(gpuwin_waits(&g) && !gpuwin_may_present(&g, &f, SW, SH));
    CHECK(gpuwin_collect(&g, &r) == GPUWIN_WAITS && !gpuwin_front(&g));
    s.done = 1;
    CHECK(gpuwin_collect(&g, &r) == GPUWIN_SHOWN && s.refs == 0);
    CHECK(same(r, 10, 20, 10 + BW, 20 + BH));                   /* the first one: all of it */
    CHECK(gpuwin_front(&g) == &g.buf[0] && same(gpuwin_place(&g), 10, 20, 10 + BW, 20 + BH));

    f.slot = 1;
    gpuwin_present(&g, &f, 0);
    CHECK(gpuwin_collect(&g, &r) == GPUWIN_SHOWN && same(r, 11, 22, 14, 26));       /* only what changed */
    f.changed = (struct win_rect){ 5, 5, 0x7fffffff, 0x7fffffff };
    gpuwin_present(&g, &f, 0);
    CHECK(gpuwin_collect(&g, &r) == GPUWIN_SHOWN && same(r, 15, 25, 10 + BW, 20 + BH));
    f.x = 12;                                                   /* it moved: where it was, and where it is */
    gpuwin_present(&g, &f, 0);
    CHECK(gpuwin_collect(&g, &r) == GPUWIN_SHOWN && same(r, 10, 20, 12 + BW, 20 + BH));
    f.ncover = 1;
    f.cover[0] = (struct win_rect){ 0, 0, 30, 30 };
    gpuwin_present(&g, &f, 0);
    CHECK(gpuwin_collect(&g, &r) == GPUWIN_SHOWN && same(r, 12, 20, 12 + BW, 20 + BH));
    CHECK(g.front.ncover == 1 && same(g.front.cover[0], 12, 20, 30, 30));           /* cut to the picture */

    s = (struct gpu_sync){ 1, -1 };
    f.slot = 0;
    gpuwin_present(&g, &f, &s);
    CHECK(gpuwin_collect(&g, &r) == GPUWIN_FAILED && s.refs == 0);
    CHECK(gpuwin_front(&g) == &g.buf[1] && !gpuwin_waits(&g));

    s = (struct gpu_sync){ 1, 0 };                              /* let go of while it waits, then the shown one */
    gpuwin_present(&g, &f, &s);
    gpuwin_detach(&g, 0);
    CHECK(s.refs == 0 && !gpuwin_waits(&g) && gpuwin_front(&g));
    gpuwin_detach(&g, 1);
    CHECK(!gpuwin_front(&g) && bo[0].refs == 0 && bo[1].refs == 0);
}

static void test_pull(void)
{
    static uint32_t px[SH][SW], want[SH][SW];
    for (int i = 0; i < PAGES * PAGE; i++) ((uint8_t *)store)[i] = (uint8_t)(roll(256));
    struct gpuwin g;
    struct display_rect r;
    gpuwin_init(&g);
    attach(&g, 0);
    for (int round = 0; round < 400; round++) {
        struct win_gpu_frame f = { .slot = 0, .x = roll(SW - BW + 1), .y = roll(SH - BH + 1), .ncover = (uint32_t)roll(5) };
        for (uint32_t i = 0; i < f.ncover; i++)
            f.cover[i] = (struct win_rect){ roll(SW) - 20, roll(SH) - 20, roll(SW), roll(40) };
        gpuwin_present(&g, &f, 0);
        CHECK(gpuwin_collect(&g, &r) == GPUWIN_SHOWN);
        struct display_rect part = { roll(SW + 20) - 10, roll(SH + 20) - 10, roll(SW + 20), roll(SH + 20) };
        for (int y = 0; y < SH; y++)
            for (int x = 0; x < SW; x++) {
                px[y][x] = 0x12345678;
                bool in = x >= part.x0 && x < part.x1 && y >= part.y0 && y < part.y1 && x >= f.x && x < f.x + BW &&
                          y >= f.y && y < f.y + BH;
                for (uint32_t i = 0; i < f.ncover; i++) {
                    const struct win_rect *c = &f.cover[i];
                    in &= !(x >= c->x && x < c->x + c->w && y >= c->y && y < c->y + c->h);
                }
                want[y][x] = in ? pixel(x - f.x, y - f.y) : 0x12345678;
            }
        gpuwin_pull(&g, &px[0][0], SW, SH, part);
        CHECK(!memcmp(px, want, sizeof(px)));
    }
    CHECK(!outside);
    gpuwin_detach(&g, -1);
}

int main(void)
{
    test_fits();
    test_slots();
    test_may_present();
    test_frames();
    test_pull();
    return test_end("gpuwin_test");
}
