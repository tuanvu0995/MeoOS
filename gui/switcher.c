/* switcher.c - see switcher.h and docs/ui/window-switcher.md. Integer math only; built into the display server and
 * on the development computer (tools/test_switcher.c). */
#include "switcher.h"
#include <string.h>
#include "appicon.h"
#include "appid.h"
#include "uitheme.h"

#define QUARTER         4       /* the backdrop is this many times smaller than the screen, both ways */
#define BLUR_RADIUS     2
#define BLUR_PASSES     2
#define BLUR_TAPS       (2 * BLUR_RADIUS + 1)
_Static_assert(BLUR_TAPS == 5, "average() divides by 5");
#define ICON_BIG        48      /* the icon that stands in for a picture */
#define ICON_SMALL      UI_DS_APP_ICON_S
#define PIC_RADIUS      2
#define THUMB_RADIUS    3       /* rounded ends of the scroll thumb */
#define ELLIPSIS        "\xE2\x80\xA6"

struct item {
    int id;                     /* -1: not set */
    const void *icon;
    uint32_t *thumb;            /* tw x th pixels, or NULL */
    uint16_t tw, th;
    bool private_window;
    bool no_thumb;              /* asked for and there was none: do not ask again while it stays near */
    char title[SWITCHER_TITLE_MAX];
    char app[APP_ID_MAX];
};

struct switcher {
    struct switcher_env env;
    size_t bytes;               /* of this block: the struct, the items, the backdrop and one blur line */
    int count;
    int cols, rows, total_rows, first;  /* first: the top visible row */
    int sel;                    /* index of the selected item */
    struct switcher_rect panel;
    uint64_t *line;             /* the blur's copy of one row or column, unpacked */
    uint32_t *back;
    int qw, qh;
    bool blurred;
    int ndirty;
    struct switcher_rect dirty[SWITCHER_DIRTY_MAX];
    struct item item[];
};

static int percent_of(const struct switcher_env *env) { return env->percent ? env->percent : 100; }
/* The real position of a logical edge */
static int real(const struct switcher *sw, int v) { return sw->env.percent ? gfx_px(v, sw->env.percent) : v; }
static int logical_w(const struct switcher *sw) { return sw->env.screen_w * 100 / percent_of(&sw->env); }
static int logical_h(const struct switcher *sw) { return sw->env.screen_h * 100 / percent_of(&sw->env); }

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* ---- dirty rectangles ---- */

static void dirty_add(struct switcher *sw, struct switcher_rect r)
{
    if (r.w <= 0 || r.h <= 0) return;
    if (sw->ndirty == SWITCHER_DIRTY_MAX) {
        /* full: one box around them all */
        int x0 = r.x, y0 = r.y, x1 = r.x + r.w, y1 = r.y + r.h;
        for (int i = 0; i < sw->ndirty; i++) {
            const struct switcher_rect *d = &sw->dirty[i];
            x0 = imin(x0, d->x); y0 = imin(y0, d->y);
            x1 = imax(x1, d->x + d->w); y1 = imax(y1, d->y + d->h);
        }
        r = (struct switcher_rect){ x0, y0, x1 - x0, y1 - y0 };
        sw->ndirty = 0;
    }
    sw->dirty[sw->ndirty++] = r;
}

static void dirty_screen(struct switcher *sw)
{
    sw->ndirty = 0;
    dirty_add(sw, (struct switcher_rect){ 0, 0, logical_w(sw), logical_h(sw) });
}

int switcher_take_dirty(struct switcher *sw, struct switcher_rect out[SWITCHER_DIRTY_MAX])
{
    int n = sw->ndirty;
    memcpy(out, sw->dirty, (size_t)n * sizeof(out[0]));
    sw->ndirty = 0;
    return n;
}

/* ---- layout ---- */

/* How many cells of this size fit beside each other, 1 to max */
static int fit(int screen, int cell, int max)
{
    int room = screen - 2 * (SWITCHER_MARGIN + SWITCHER_PAD);
    return clamp((room + SWITCHER_GAP) / (cell + SWITCHER_GAP), 1, max);
}

static int span(int n, int cell) { return 2 * SWITCHER_PAD + n * cell + (n - 1) * SWITCHER_GAP; }

static void layout(struct switcher *sw)
{
    if (!sw->count) {
        sw->cols = sw->rows = sw->total_rows = sw->first = 0;
        sw->panel = (struct switcher_rect){ 0, 0, 0, 0 };
        return;
    }
    sw->cols = imin(fit(logical_w(sw), SWITCHER_CELL_W, SWITCHER_MAX_COLS), sw->count);
    sw->total_rows = (sw->count + sw->cols - 1) / sw->cols;
    sw->rows = imin(fit(logical_h(sw), SWITCHER_CELL_H, SWITCHER_MAX_ROWS), sw->total_rows);
    sw->first = clamp(sw->first, 0, sw->total_rows - sw->rows);
    sw->panel.w = span(sw->cols, SWITCHER_CELL_W);
    sw->panel.h = span(sw->rows, SWITCHER_CELL_H);
    sw->panel.x = (logical_w(sw) - sw->panel.w) / 2;
    sw->panel.y = (logical_h(sw) - sw->panel.h) / 2;
}

static bool visible(const struct switcher *sw, int i)
{
    return sw->cols && i >= sw->first * sw->cols && i < imin(sw->count, (sw->first + sw->rows) * sw->cols);
}

/* The rows whose pictures are kept */
static bool near_view(const struct switcher *sw, int i)
{
    return sw->cols && i >= (sw->first - 1) * sw->cols && i < (sw->first + sw->rows + 1) * sw->cols;
}

static struct switcher_rect cell_rect(const struct switcher *sw, int i)
{
    int col = i % sw->cols, row = i / sw->cols - sw->first;
    return (struct switcher_rect){
        sw->panel.x + SWITCHER_PAD + col * (SWITCHER_CELL_W + SWITCHER_GAP),
        sw->panel.y + SWITCHER_PAD + row * (SWITCHER_CELL_H + SWITCHER_GAP),
        SWITCHER_CELL_W, SWITCHER_CELL_H,
    };
}

static void dirty_cell(struct switcher *sw, int i)
{
    if (visible(sw, i)) dirty_add(sw, cell_rect(sw, i));
}

/* ---- pictures and items ---- */

static void drop_thumb(struct switcher *sw, struct item *it)
{
    if (!it->thumb) return;
    size_t n = (size_t)it->tw * it->th * sizeof(uint32_t);
    memset(it->thumb, 0, n);
    sw->env.free(it->thumb, n, sw->env.arg);
    it->thumb = NULL;
}

/* Free the pictures of the rows that are no longer near the view */
static void evict(struct switcher *sw)
{
    for (int i = 0; i < sw->count; i++) {
        if (near_view(sw, i)) continue;
        drop_thumb(sw, &sw->item[i]);
        sw->item[i].no_thumb = false;
    }
}

static int index_of(const struct switcher *sw, int id)
{
    if (id >= 0)
        for (int i = 0; i < sw->count; i++)
            if (sw->item[i].id == id) return i;
    return -1;
}

/* Copy a text into a fixed buffer, never ending inside a UTF-8 character */
static void copy_text(char *dst, size_t size, const char *src)
{
    size_t n = 0;
    if (src)
        while (n + 1 < size && src[n]) n++;
    if (src && src[n])
        while (n > 0 && ((uint8_t)src[n] & 0xC0) == 0x80) n--;
    if (n) memcpy(dst, src, n);
    memset(dst + n, 0, size - n);
}

/* ---- life ---- */

struct switcher *switcher_open(const struct switcher_env *env, int count)
{
    if (!env || count < 1 || env->screen_w < 1 || env->screen_h < 1) return NULL;
    int qw = (env->screen_w + QUARTER - 1) / QUARTER, qh = (env->screen_h + QUARTER - 1) / QUARTER;
    size_t fixed = sizeof(struct switcher) + (size_t)imax(qw, qh) * sizeof(uint64_t)
                   + (size_t)qw * qh * sizeof(uint32_t);
    if ((size_t)count > (SIZE_MAX - fixed) / sizeof(struct item)) return NULL;
    size_t bytes = fixed + (size_t)count * sizeof(struct item);
    struct switcher *sw = env->alloc(bytes, env->arg);
    if (!sw) return NULL;
    memset(sw, 0, bytes);
    sw->env = *env;
    sw->bytes = bytes;
    sw->count = count;
    for (int i = 0; i < count; i++) sw->item[i].id = -1;
    sw->line = (uint64_t *)&sw->item[count];    /* aligned: an item holds pointers */
    sw->back = (uint32_t *)(sw->line + imax(qw, qh));
    sw->qw = qw;
    sw->qh = qh;
    layout(sw);
    dirty_screen(sw);
    return sw;
}

void switcher_close(struct switcher *sw)
{
    if (!sw) return;
    for (int i = 0; i < sw->count; i++) drop_thumb(sw, &sw->item[i]);
    struct switcher_env env = sw->env;
    size_t bytes = sw->bytes;
    memset(sw, 0, bytes);
    env.free(sw, bytes, env.arg);
}

void switcher_set_item(struct switcher *sw, int index, const struct switcher_item *item)
{
    if (index < 0 || index >= sw->count) return;
    struct item *it = &sw->item[index];
    if (it->id != item->id || item->private_window) {
        drop_thumb(sw, it);
        it->no_thumb = false;
    }
    it->id = item->id;
    it->icon = item->icon;
    it->private_window = item->private_window;
    copy_text(it->title, sizeof(it->title), item->title);
    copy_text(it->app, sizeof(it->app), item->app);
    dirty_cell(sw, index);
}

void switcher_remove(struct switcher *sw, int id)
{
    int i = index_of(sw, id);
    if (i < 0) return;
    struct switcher_rect old = sw->panel;
    drop_thumb(sw, &sw->item[i]);
    memmove(&sw->item[i], &sw->item[i + 1], (size_t)(sw->count - i - 1) * sizeof(sw->item[0]));
    sw->count--;
    memset(&sw->item[sw->count], 0, sizeof(sw->item[0]));      /* the block keeps its size until close */
    if (i < sw->sel || sw->sel >= sw->count) sw->sel = imax(sw->sel - 1, 0);
    layout(sw);
    if (sw->count) {
        int row = sw->sel / sw->cols;
        sw->first = clamp(sw->first, imax(0, row - sw->rows + 1), imin(row, sw->total_rows - sw->rows));
    }
    evict(sw);
    dirty_add(sw, old);         /* the new panel lies inside the old one: both are centred, it is not larger */
}

int switcher_count(const struct switcher *sw) { return sw->count; }

/* ---- selection ---- */

/* Select item i and scroll as far as it takes to show its row */
static void move_to(struct switcher *sw, int i)
{
    int old = sw->sel, row = i / sw->cols;
    sw->sel = i;
    int first = clamp(sw->first, row - sw->rows + 1, row);
    if (first != sw->first) {
        sw->first = first;
        evict(sw);
        dirty_add(sw, sw->panel);
    } else if (i != old) {
        dirty_cell(sw, old);
        dirty_cell(sw, i);
    }
}

void switcher_step(struct switcher *sw, enum switcher_step step)
{
    if (!sw->count) return;
    int i = sw->sel;
    switch (step) {
    case SWITCHER_NEXT: i = (i + 1) % sw->count; break;
    case SWITCHER_PREV: i = (i + sw->count - 1) % sw->count; break;
    case SWITCHER_UP:   if (i >= sw->cols) i -= sw->cols; break;
    case SWITCHER_DOWN:
        /* from the row above an incomplete last row, a column that it lacks leads to its last window */
        if (i / sw->cols < sw->total_rows - 1) i = imin(i + sw->cols, sw->count - 1);
        break;
    }
    move_to(sw, i);             /* also scrolls back to the selection after the wheel */
}

void switcher_select(struct switcher *sw, int id)
{
    int i = index_of(sw, id);
    if (i >= 0) move_to(sw, i);
}

void switcher_wheel(struct switcher *sw, int rows)
{
    if (!sw->count) return;
    int max = sw->total_rows - sw->rows;
    int first = clamp(sw->first + clamp(rows, -sw->total_rows, sw->total_rows), 0, max);
    if (first == sw->first) return;
    sw->first = first;
    int row = clamp(sw->sel / sw->cols, first, first + sw->rows - 1);
    sw->sel = imin(row * sw->cols + sw->sel % sw->cols, sw->count - 1);
    evict(sw);
    dirty_add(sw, sw->panel);
}

int switcher_selected_id(const struct switcher *sw) { return sw->count ? sw->item[sw->sel].id : -1; }

int switcher_hit(const struct switcher *sw, int x, int y)
{
    for (int i = sw->first * sw->cols; visible(sw, i); i++) {
        struct switcher_rect r = cell_rect(sw, i);
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) return sw->item[i].id;
    }
    return -1;
}

struct switcher_rect switcher_panel(const struct switcher *sw) { return sw->panel; }

bool switcher_cell(const struct switcher *sw, int id, struct switcher_rect *out)
{
    int i = index_of(sw, id);
    if (i < 0 || !visible(sw, i)) return false;
    *out = cell_rect(sw, i);
    return true;
}

/* ---- pictures ---- */

static bool wants(const struct item *it) { return it->id >= 0 && !it->thumb && !it->no_thumb && !it->private_window; }

static int wanted_in(const struct switcher *sw, int from, int to)
{
    for (int i = imax(from, 0); i < imin(to, sw->count); i++)
        if (wants(&sw->item[i])) return sw->item[i].id;
    return -1;
}

int switcher_next_wanted(const struct switcher *sw, bool visible_only)
{
    if (!sw->count) return -1;
    int top = sw->first * sw->cols, end = (sw->first + sw->rows) * sw->cols;
    int id = wanted_in(sw, top, end);
    if (id < 0 && !visible_only) id = wanted_in(sw, end, end + sw->cols);
    if (id < 0 && !visible_only) id = wanted_in(sw, top - sw->cols, top);
    return id;
}

/* Shrink a w x h picture into dw x dh: four samples of the source for every pixel, so the time depends on the
 * size of the result and not on the size of the window. */
static void shrink(uint32_t *dst, int dw, int dh, const uint32_t *src, int stride, int w, int h)
{
    for (int y = 0; y < dh; y++) {
        const uint32_t *top = src + (size_t)((4 * y + 1) * h / (4 * dh)) * stride;
        const uint32_t *low = src + (size_t)((4 * y + 3) * h / (4 * dh)) * stride;
        for (int x = 0; x < dw; x++) {
            int l = (4 * x + 1) * w / (4 * dw), r = (4 * x + 3) * w / (4 * dw);
            uint32_t a = top[l], b = top[r], c = low[l], d = low[r];
            uint32_t rb = (a & 0xFF00FF) + (b & 0xFF00FF) + (c & 0xFF00FF) + (d & 0xFF00FF) + 0x020002;
            uint32_t g = (a & 0x00FF00) + (b & 0x00FF00) + (c & 0x00FF00) + (d & 0x00FF00) + 0x000200;
            *dst++ = 0xFF000000u | ((rb >> 2) & 0xFF00FF) | ((g >> 2) & 0x00FF00);
        }
    }
}

int switcher_put_thumb(struct switcher *sw, int id, const uint32_t *pixels, int stride, int w, int h)
{
    int i = index_of(sw, id);
    if (i < 0 || !near_view(sw, i) || sw->item[i].private_window) return 0;
    struct item *it = &sw->item[i];
    drop_thumb(sw, it);
    it->no_thumb = true;
    dirty_cell(sw, i);
    if (!pixels || w < 1 || h < 1 || stride < w) return 0;
    int dw = w, dh = h;                                 /* a small window is shown as it is, never enlarged */
    const int bw = real(sw, SWITCHER_PIC_W), bh = real(sw, SWITCHER_PIC_H);     /* the box, in real pixels */
    if (w > bw || h > bh) {
        if ((int64_t)w * bh >= (int64_t)h * bw) {
            dw = bw;
            dh = imax(1, (int)((int64_t)h * bw / w));
        } else {
            dh = bh;
            dw = imax(1, (int)((int64_t)w * bh / h));
        }
    }
    it->thumb = sw->env.alloc((size_t)dw * dh * sizeof(uint32_t), sw->env.arg);
    if (!it->thumb) return -1;
    it->tw = (uint16_t)dw;
    it->th = (uint16_t)dh;
    it->no_thumb = false;
    shrink(it->thumb, dw, dh, pixels, stride, w, h);
    return 0;
}

bool switcher_thumb_size(const struct switcher *sw, int id, int *w, int *h)
{
    int i = index_of(sw, id);
    if (i < 0 || !sw->item[i].thumb) return false;
    *w = sw->item[i].tw;
    *h = sw->item[i].th;
    return true;
}

/* ---- backdrop ---- */

/* A pixel as three sums side by side, 21 bits each (red at 42, green at 21, blue at 0), so that the blur adds and
 * divides the three channels at once */
static inline uint64_t unpack(uint32_t c)
{
    return (uint64_t)(c & 0xFF0000) << 26 | (uint64_t)(c & 0x00FF00) << 13 | (c & 0x0000FF);
}

/* The pixel of BLUR_TAPS summed pixels, every channel rounded. x * 1639 >> 13 is x / 5 up to 1277 (255 * 5 + 2),
 * and the product stays within the channel's 21 bits. */
static inline uint32_t average(uint64_t sum)
{
    uint64_t q = (sum + ((uint64_t)2 << 42 | (uint64_t)2 << 21 | 2)) * 1639;
    return 0xFF000000u | ((uint32_t)(q >> 39) & 0xFF0000) | ((uint32_t)(q >> 26) & 0x00FF00)
           | ((uint32_t)(q >> 13) & 0x0000FF);
}

/* One box filter pass over n pixels that lie `step` apart, the ends repeated; `line` holds n pixels */
static void box_line(uint32_t *px, int step, int n, uint64_t *line)
{
    for (int i = 0; i < n; i++) line[i] = unpack(px[(size_t)i * step]);
    uint64_t sum = 0;
    for (int k = -BLUR_RADIUS; k <= BLUR_RADIUS; k++) sum += line[clamp(k, 0, n - 1)];
    for (int i = 0; i < n; i++) {
        px[(size_t)i * step] = average(sum);
        sum += line[imin(i + BLUR_RADIUS + 1, n - 1)] - line[imax(i - BLUR_RADIUS, 0)];
    }
}

void switcher_blur(struct switcher *sw, const struct gfx_surface *screen)
{
    int w = imin(screen->w, sw->env.screen_w), h = imin(screen->h, sw->env.screen_h);
    if (w < 1 || h < 1) return;
    uint32_t *out = sw->back;
    for (int y = 0; y < sw->qh; y++) {
        const uint32_t *top = screen->px + (size_t)imin(y * QUARTER + 1, h - 1) * screen->stride;
        const uint32_t *low = screen->px + (size_t)imin(y * QUARTER + 3, h - 1) * screen->stride;
        for (int x = 0; x < sw->qw; x++) {
            int l = imin(x * QUARTER + 1, w - 1), r = imin(x * QUARTER + 3, w - 1);
            uint32_t a = top[l], b = top[r], c = low[l], d = low[r];
            uint32_t rb = (a & 0xFF00FF) + (b & 0xFF00FF) + (c & 0xFF00FF) + (d & 0xFF00FF) + 0x020002;
            uint32_t g = (a & 0x00FF00) + (b & 0x00FF00) + (c & 0x00FF00) + (d & 0x00FF00) + 0x000200;
            *out++ = 0xFF000000u | ((rb >> 2) & 0xFF00FF) | ((g >> 2) & 0x00FF00);
        }
    }
    for (int pass = 0; pass < BLUR_PASSES; pass++) {
        for (int y = 0; y < sw->qh; y++) box_line(sw->back + (size_t)y * sw->qw, 1, sw->qw, sw->line);
        for (int x = 0; x < sw->qw; x++) box_line(sw->back + x, sw->qw, sw->qh, sw->line);
    }
    sw->blurred = true;
    dirty_screen(sw);
}

/* A column of the backdrop blended between the rows a and c, fy eighths from a: red with blue, and green, both
 * eight-fold */
struct column { uint32_t rb, g; };

static inline struct column column_at(const uint32_t *a, const uint32_t *c, int i, int last, uint32_t fy)
{
    i = clamp(i, 0, last);
    return (struct column){ (a[i] & 0xFF00FF) * (8 - fy) + (c[i] & 0xFF00FF) * fy,
                            (a[i] & 0x00FF00) * (8 - fy) + (c[i] & 0x00FF00) * fy };
}

static inline uint32_t blend(uint32_t rb, uint32_t g)
{
    return 0xFF000000u | ((rb >> 6) & 0xFF00FF) | ((g >> 6) & 0x00FF00);
}

/* Scale the backdrop up into [x0,x1) x [y0,y1), bilinear. In eighths of a backdrop pixel, the centre of screen
 * pixel n lies at 2n - 3: the screen pixels 4k + 2 to 4k + 5 lie 1, 3, 5 and 7 eighths from column k towards
 * column k + 1. Each of them is the one before plus the same step, so only the columns are multiplied. */
static void backdrop(const struct switcher *sw, struct gfx_surface *d, int x0, int y0, int x1, int y1)
{
    x0 = imax(x0, d->cx0); y0 = imax(y0, d->cy0);
    x1 = imin(x1, d->cx1); y1 = imin(y1, d->cy1);
    if (x0 >= x1) return;
    int last = sw->qw - 1, first = (2 * x0 - 3) >> 3;
    for (int y = y0; y < y1; y++) {
        int v = 2 * y - 3;
        uint32_t fy = (uint32_t)v & 7;
        const uint32_t *a = sw->back + (size_t)clamp(v >> 3, 0, sw->qh - 1) * sw->qw;
        const uint32_t *c = sw->back + (size_t)clamp((v >> 3) + 1, 0, sw->qh - 1) * sw->qw;
        uint32_t *out = d->px + (size_t)y * d->stride;
        struct column l = column_at(a, c, first, last, fy);
        for (int k = first, x = x0; x < x1; k++) {
            struct column r = column_at(a, c, k + 1, last, fy);
            uint32_t drb = (r.rb - l.rb) * 2, dg = (r.g - l.g) * 2;          /* may wrap; the sums do not */
            uint32_t rb = l.rb * 7 + r.rb, g = l.g * 7 + r.g;                /* at pixel 4k + 2 */
            int start = 4 * k + 2;
            if (x == start && x1 - x >= 4) {
                out[x]     = blend(rb, g);
                out[x + 1] = blend(rb + drb, g + dg);
                out[x + 2] = blend(rb + 2 * drb, g + 2 * dg);
                out[x + 3] = blend(rb + 3 * drb, g + 3 * dg);
                x += 4;
            } else {                                                        /* cut off by the rectangle */
                for (; x < x1 && x < start + 4; x++)
                    out[x] = blend(rb + (uint32_t)(x - start) * drb, g + (uint32_t)(x - start) * dg);
            }
            l = r;
        }
    }
}

/* ---- drawing ---- */

/* The app icon and the title in the small face, the pair centred in `room` pixels from x; the title is cut with an
 * ellipsis only when the pair does not fit */
static void label_draw(struct gfx_surface *s, int x, int y, int room, const struct item *it, uint32_t color)
{
    int adv = gfx_font_advance(GFX_SMALL), max = (room - ICON_SMALL - UI_DS_SP3) / adv;
    const char *title = it->title, *end = title + strlen(title), *p = title, *cut = title;
    int chars = 0;
    while (p < end && chars <= max) {
        uint32_t cp;
        if (chars == max - 1) cut = p;
        p += gfx_utf8_next(p, end, &cp);
        chars++;
    }
    bool fits = chars <= max;
    x += (room - ICON_SMALL - UI_DS_SP3 - (fits ? chars : max) * adv) / 2;
    appicon_draw(s, x, y, ICON_SMALL, it->icon, APPICON_BYTES, it->app, it->app[0] ? NULL : it->title);
    x += ICON_SMALL + UI_DS_SP3;
    y += (ICON_SMALL - gfx_font_height(GFX_SMALL)) / 2;
    if (fits) {
        gfx_text(s, GFX_SMALL, x, y, title, color);
        return;
    }
    int w = gfx_text_n(s, GFX_SMALL, x, y, title, (int)(cut - title), color);
    gfx_text(s, GFX_SMALL, x + w, y, ELLIPSIS, color);
}

static void cell_draw(struct gfx_surface *s, const struct switcher *sw, int i, bool dark)
{
    const struct item *it = &sw->item[i];
    struct switcher_rect c = cell_rect(sw, i);
    bool sel = i == sw->sel;
    uint32_t panel = dark ? UI_DS_DARK_BAR_BG : UI_DS_LIGHT_BAR_BG;
    uint32_t line = dark ? UI_DS_DARK_LINE : UI_DS_LIGHT_LINE;
    uint32_t fill = sel ? UI_DS_PINK : panel;
    uint32_t text = sel ? (dark ? UI_DS_DARK_ON_ACCENT : UI_DS_LIGHT_ON_ACCENT)
                        : (dark ? UI_DS_DARK_TEXT : UI_DS_LIGHT_TEXT);
    if (real(sw, c.x) >= s->cx1 || real(sw, c.y) >= s->cy1 || real(sw, c.x + c.w) <= s->cx0 || real(sw, c.y + c.h) <= s->cy0)
        return;
    if (sel) gfx_fill(s, c.x, c.y, c.w, c.h, fill);

    int bx = c.x + SWITCHER_PAD, by = c.y + SWITCHER_PAD;
    int w = SWITCHER_PIC_W, h = SWITCHER_PIC_H, x = bx, y = by;
    if (it->thumb) {
        /* the picture has a size of its own, in real pixels */
        w = it->tw; h = it->th;
        x = real(sw, bx) + (real(sw, bx + SWITCHER_PIC_W) - real(sw, bx) - w) / 2;
        y = real(sw, by) + (real(sw, by + SWITCHER_PIC_H) - real(sw, by) - h) / 2;
        const int scale = s->scale;
        s->scale = 0;
        struct gfx_surface pic;
        gfx_surface_init(&pic, it->thumb, w, h, w);
        gfx_blit(s, x, y, &pic, 0, 0, w, h);
        /* the picture's corner pixels lie outside the rounded border */
        gfx_fill(s, x, y, 1, 1, fill);
        gfx_fill(s, x + w - 1, y, 1, 1, fill);
        gfx_fill(s, x, y + h - 1, 1, 1, fill);
        gfx_fill(s, x + w - 1, y + h - 1, 1, 1, fill);
        gfx_rrect_border(s, x, y, w, h, real(sw, PIC_RADIUS),
                         sw->env.percent ? gfx_line_px(UI_DS_BORDER, sw->env.percent) : UI_DS_BORDER, line);
        s->scale = scale;
    } else {
        appicon_draw(s, bx + (SWITCHER_PIC_W - ICON_BIG) / 2, by + (SWITCHER_PIC_H - ICON_BIG) / 2, ICON_BIG,
                     it->icon, APPICON_BYTES, it->app, it->app[0] ? NULL : it->title);
        gfx_rrect_border(s, x, y, w, h, PIC_RADIUS, UI_DS_BORDER, line);
    }

    label_draw(s, bx, by + SWITCHER_PIC_H + SWITCHER_LABEL_GAP, SWITCHER_PIC_W, it, text);
}

/* At the right, against the panel's border, over the height of the cells; only when not every row is in view */
static void scroll_thumb_draw(struct gfx_surface *s, const struct switcher *sw, bool dark)
{
    if (sw->total_rows <= sw->rows) return;
    int track = sw->panel.h - 2 * SWITCHER_PAD;
    int h = imin(track, imax(SWITCHER_THUMB_MIN, (int)((int64_t)track * sw->rows / sw->total_rows)));
    int y = sw->panel.y + SWITCHER_PAD + (int)((int64_t)(track - h) * sw->first / (sw->total_rows - sw->rows));
    gfx_rrect(s, sw->panel.x + sw->panel.w - UI_DS_BORDER - UI_DS_SCROLL_THUMB, y, UI_DS_SCROLL_THUMB, h,
              THUMB_RADIUS, dark ? UI_DS_DARK_LINE : UI_DS_LIGHT_LINE);
}

void switcher_draw(struct switcher *sw, struct gfx_surface *dst, const struct switcher_rect *clip, bool dark)
{
    int cx0 = dst->cx0, cy0 = dst->cy0, cx1 = dst->cx1, cy1 = dst->cy1;
    if (clip) gfx_clip(dst, clip->x, clip->y, clip->w, clip->h);
    struct switcher_rect p = sw->panel;
    /* the panel in real pixels, for the backdrop around it and the clip */
    const struct switcher_rect q = p.w ? (struct switcher_rect){ real(sw, p.x), real(sw, p.y), real(sw, p.x + p.w) - real(sw, p.x),
                                                                real(sw, p.y + p.h) - real(sw, p.y) }
                                       : p;
    if (sw->blurred) {
        /* around the panel only: the panel is opaque */
        int w = imin(dst->w, sw->env.screen_w), h = imin(dst->h, sw->env.screen_h);
        if (!p.w) {
            backdrop(sw, dst, 0, 0, w, h);
        } else {
            backdrop(sw, dst, 0, 0, w, q.y);
            backdrop(sw, dst, 0, q.y + q.h, w, h);
            backdrop(sw, dst, 0, imax(q.y, 0), q.x, imin(q.y + q.h, h));
            backdrop(sw, dst, q.x + q.w, imax(q.y, 0), w, imin(q.y + q.h, h));
        }
    }
    if (p.w && dst->cx0 < q.x + q.w && dst->cx1 > q.x && dst->cy0 < q.y + q.h && dst->cy1 > q.y) {
        gfx_fill(dst, p.x, p.y, p.w, p.h, dark ? UI_DS_DARK_BAR_BG : UI_DS_LIGHT_BAR_BG);
        gfx_rrect_border(dst, p.x, p.y, p.w, p.h, UI_DS_RADIUS_NONE, UI_DS_BORDER,
                         dark ? UI_DS_DARK_LINE : UI_DS_LIGHT_LINE);
        for (int i = sw->first * sw->cols; visible(sw, i); i++) cell_draw(dst, sw, i, dark);
        scroll_thumb_draw(dst, sw, dark);
    }
    dst->cx0 = cx0; dst->cy0 = cy0; dst->cx1 = cx1; dst->cy1 = cy1;
}
