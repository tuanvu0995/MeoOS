/* Damage history and the copy from scattered pages: see gui/screencopy.h. */
#include <string.h>
#include "screencopy.h"

#define PAGE_BYTES 4096u

static struct display_rect box(struct display_rect a, struct display_rect b)
{
    return (struct display_rect){ a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0,
                                  a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1 };
}

void dh_record(struct damage_history *h, const struct display_rect *r, int n)
{
    h->head = (h->head + 1) % DH_FRAMES;
    if (h->count < DH_FRAMES) h->count++;
    if (n <= DH_RECTS) {
        h->frame[h->head].n = n;
        for (int i = 0; i < n; i++) h->frame[h->head].r[i] = r[i];
        return;
    }
    struct display_rect all = r[0];
    for (int i = 1; i < n; i++) all = box(all, r[i]);
    h->frame[h->head].n = 1;
    h->frame[h->head].r[0] = all;
}

int dh_replay(const struct damage_history *h, uint32_t age, struct display_rect *out)
{
    if (!age || age > DH_FRAMES || age - 1 > (uint32_t)h->count) return -1;
    int n = 0;
    for (uint32_t k = 0; k + 1 < age; k++) {
        int at = (h->head - (int)k + DH_FRAMES) % DH_FRAMES;
        for (int i = 0; i < h->frame[at].n; i++) out[n++] = h->frame[at].r[i];
    }
    return n;
}

int dh_with_missed(const struct damage_history *h, uint32_t age, const struct display_rect *r, int n, int max,
                   struct display_rect screen, struct display_rect *out)
{
    int old = n > max ? -1 : dh_replay(h, age, out + n);
    if (old < 0) {
        out[0] = screen;
        return 1;
    }
    for (int i = 0; i < n; i++) out[i] = r[i];
    return n + old;
}

bool screen_copy_pages(void *dst, int dst_pitch, screen_page_fn page, void *ctx, uint64_t src_size, int w, int h,
                       const struct display_rect *r, int n)
{
    if (w <= 0 || h <= 0 || dst_pitch < 0 || (uint64_t)dst_pitch < (uint64_t)w * 4 ||
        src_size / 4 / (uint64_t)w < (uint64_t)h) return false;
    for (int i = 0; i < n; i++) {
        int x0 = r[i].x0 < 0 ? 0 : r[i].x0, y0 = r[i].y0 < 0 ? 0 : r[i].y0;
        int x1 = r[i].x1 > w ? w : r[i].x1, y1 = r[i].y1 > h ? h : r[i].y1;
        for (int y = y0; y < y1 && x0 < x1; y++) {
            uint64_t off = ((uint64_t)y * (uint64_t)w + (uint64_t)x0) * 4, left = (uint64_t)(x1 - x0) * 4;
            uint8_t *to = (uint8_t *)dst + (size_t)y * (size_t)dst_pitch + (size_t)x0 * 4;
            while (left) {                              /* a row may cross a page */
                uint64_t in = off % PAGE_BYTES, part = PAGE_BYTES - in < left ? PAGE_BYTES - in : left;
                const uint8_t *from = page(ctx, off - in);
                if (!from) return false;
                memcpy(to, from + in, (size_t)part);
                to += part; off += part; left -= part;
            }
        }
    }
    return true;
}
