/* The GPU picture of a window (gpuwin.h; docs/graphics/gpu-window-buffers.md). */
#include "gpuwin.h"
#include <stddef.h>
#include <string.h>
#include "gpu.h"

#define PAGE 4096u

bool gpuwin_fits(uint64_t size, uint64_t offset, int w, int h, int stride)
{
    if (w <= 0 || h <= 0 || w > WIN_GPU_SIDE_MAX || h > WIN_GPU_SIDE_MAX || stride < w * 4 || stride % WIN_GPU_STRIDE ||
        stride > WIN_GPU_SIDE_MAX * 8 || offset % 4 || offset > size) return false;
    return (uint64_t)stride * (uint64_t)h <= size - offset;     /* whole rows: what a program may map and bind */
}

void gpuwin_init(struct gpuwin *g) { *g = (struct gpuwin){ .front.slot = -1, .next.slot = -1 }; }

static struct display_rect frame_place(const struct gpuwin *g, const struct gpuwin_frame *f)
{
    if (f->slot < 0) return (struct display_rect){ 0, 0, 0, 0 };
    const struct gpuwin_buf *b = &g->buf[f->slot];
    return (struct display_rect){ f->x, f->y, f->x + b->w, f->y + b->h };
}

static bool clip(struct display_rect *r, struct display_rect to)
{
    if (r->x0 < to.x0) r->x0 = to.x0;
    if (r->y0 < to.y0) r->y0 = to.y0;
    if (r->x1 > to.x1) r->x1 = to.x1;
    if (r->y1 > to.y1) r->y1 = to.y1;
    return r->x0 < r->x1 && r->y0 < r->y1;
}

static struct display_rect join(struct display_rect a, struct display_rect b)
{
    if (a.x0 >= a.x1 || a.y0 >= a.y1) return b;
    if (b.x0 >= b.x1 || b.y0 >= b.y1) return a;
    return (struct display_rect){ a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0,
                                  a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1 };
}

int gpuwin_attach(struct gpuwin *g, const struct gpuwin_buf *b)
{
    static uint32_t last;
    for (int i = 0; i < WIN_GPU_SLOTS; i++) {
        if (g->buf[i].bo) continue;
        g->buf[i] = *b;
        if (++last < WIN_GPU_ID_FIRST) last = WIN_GPU_ID_FIRST;
        g->buf[i].id = last;
        return i;
    }
    return -1;
}

bool gpuwin_any(const struct gpuwin *g)
{
    for (int i = 0; i < WIN_GPU_SLOTS; i++) if (g->buf[i].bo) return true;
    return false;
}

static void next_drop(struct gpuwin *g)
{
    if (g->fence) gpu_sync_put(g->fence);
    g->fence = NULL;
    g->next.slot = -1;
}

void gpuwin_detach(struct gpuwin *g, int slot)
{
    for (int i = 0; i < WIN_GPU_SLOTS; i++) {
        if ((slot >= 0 && slot != i) || !g->buf[i].bo) continue;
        if (g->next.slot == i) next_drop(g);
        if (g->front.slot == i) g->front = (struct gpuwin_frame){ .slot = -1 };
        gpu_bo_put_later(g->buf[i].bo);
        g->buf[i] = (struct gpuwin_buf){ 0 };
    }
}

bool gpuwin_may_present(const struct gpuwin *g, const struct win_gpu_frame *f, int sw, int sh)
{
    if (g->next.slot >= 0 || f->slot < 0 || f->slot >= WIN_GPU_SLOTS || f->ncover > WIN_GPU_COVERS) return false;
    const struct gpuwin_buf *b = &g->buf[f->slot];
    return b->bo && f->x >= 0 && f->y >= 0 && b->w <= sw && b->h <= sh && f->x <= sw - b->w && f->y <= sh - b->h;
}

/* A rectangle of a program, cut to 'to'; empty if nothing is left. No sum of its numbers is made before they are
 * known to be small. */
static struct display_rect taken(const struct win_rect *r, struct display_rect to)
{
    struct display_rect out = { 0, 0, 0, 0 };
    int w = to.x1 - to.x0, h = to.y1 - to.y0;
    if (r->w <= 0 || r->h <= 0 || r->x >= w || r->y >= h || r->x < -WIN_GPU_SIDE_MAX || r->y < -WIN_GPU_SIDE_MAX) return out;
    out = (struct display_rect){ to.x0 + r->x, to.y0 + r->y, r->w > w - r->x ? to.x1 : to.x0 + r->x + r->w,
                                 r->h > h - r->y ? to.y1 : to.y0 + r->y + r->h };
    return clip(&out, to) ? out : (struct display_rect){ 0, 0, 0, 0 };
}

static bool same_look(const struct gpuwin *g)
{
    const struct gpuwin_frame *a = &g->front, *b = &g->next;
    struct display_rect pa = frame_place(g, a), pb = frame_place(g, b);
    return !memcmp(&pa, &pb, sizeof(pa)) && a->ncover == b->ncover &&
           !memcmp(a->cover, b->cover, (size_t)a->ncover * sizeof(a->cover[0]));
}

void gpuwin_present(struct gpuwin *g, const struct win_gpu_frame *f, struct gpu_sync *fence)
{
    g->next = (struct gpuwin_frame){ .slot = f->slot, .x = f->x, .y = f->y };
    const struct display_rect place = frame_place(g, &g->next);
    const struct display_rect surface = { 0, 0, WIN_GPU_SIDE_MAX, WIN_GPU_SIDE_MAX };
    for (uint32_t i = 0; i < f->ncover; i++) {
        struct display_rect c = taken(&f->cover[i], surface);
        if (clip(&c, place)) g->next.cover[g->next.ncover++] = c;
    }
    g->changed = taken(&f->changed, place);
    g->fence = fence;
}

bool gpuwin_waits(const struct gpuwin *g) { return g->next.slot >= 0; }

enum gpuwin_step gpuwin_collect(struct gpuwin *g, struct display_rect *changed)
{
    if (g->next.slot < 0) return GPUWIN_IDLE;
    int done = g->fence ? gpu_sync_done(g->fence) : 1;
    if (!done) return GPUWIN_WAITS;
    if (done < 0) {
        next_drop(g);
        return GPUWIN_FAILED;
    }
    *changed = same_look(g) ? g->changed : join(frame_place(g, &g->front), frame_place(g, &g->next));
    g->front = g->next;
    next_drop(g);
    return GPUWIN_SHOWN;
}

const struct gpuwin_buf *gpuwin_front(const struct gpuwin *g)
{
    return g->front.slot < 0 ? NULL : &g->buf[g->front.slot];
}

struct display_rect gpuwin_place(const struct gpuwin *g) { return frame_place(g, &g->front); }

/* One run of a row, which may lie in two pages or more. Pages that cannot be read (a lost GPU) leave it as it is. */
static void copy_run(const struct gpuwin_buf *b, uint64_t from, uint32_t *to, uint32_t bytes)
{
    while (bytes) {
        uint32_t in = (uint32_t)(from % PAGE), n = PAGE - in < bytes ? PAGE - in : bytes;
        const uint8_t *page = gpu_bo_page(b->bo, from - in);
        if (page) memcpy(to, page + in, n);
        from += n;
        to += n / 4;
        bytes -= n;
    }
}

void gpuwin_pull(const struct gpuwin *g, uint32_t *px, int sw, int sh, struct display_rect r)
{
    const struct gpuwin_buf *b = gpuwin_front(g);
    const struct display_rect place = gpuwin_place(g);
    if (!b || !clip(&r, place) || !clip(&r, (struct display_rect){ 0, 0, sw, sh })) return;
    for (int y = r.y0; y < r.y1; y++)
        for (int x = r.x0, end; x < r.x1; x = end) {
            end = r.x1;
            bool under = false;
            for (int i = 0; i < g->front.ncover; i++) {
                const struct display_rect *c = &g->front.cover[i];
                if (y < c->y0 || y >= c->y1 || x >= c->x1) continue;
                if (x >= c->x0) { under = true; end = c->x1 < r.x1 ? c->x1 : r.x1; break; }
                if (c->x0 < end) end = c->x0;
            }
            if (!under)
                copy_run(b, b->offset + ((uint64_t)(y - place.y0) * (uint64_t)b->stride + (uint64_t)(x - place.x0)) * 4,
                         px + (size_t)y * (size_t)sw + x, (uint32_t)(end - x) * 4);
        }
}
