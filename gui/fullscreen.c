/* The rules of full screen windows: see fullscreen.h. */
#include "fullscreen.h"
#include "c3os_syscall.h"       /* C3_EPERM, C3_EAGAIN */
#include "icons.h"

#define HINT_Y      24
#define HINT_H      28
#define HINT_PAD    12
#define HINT_BORDER 1
/* The same in both themes: the line lies on the app's picture */
#define HINT_INK    0xFFF7F4ECu
#define HINT_BG     0xFF14171Du
#define HINT_LINE   0xFF4C566Au

static const char *const before = "Press ", *const after = " to leave full screen";

void fs_pressed(struct fs_press *p, uint32_t now_ms)
{
    p->ms = now_ms;
    p->fresh = true;
}

void fs_used(struct fs_press *p) { p->fresh = false; }

int fs_may_enter(const struct fs_asker *a, const struct fs_press *p, uint32_t now_ms)
{
    if (a->locked) return -C3_EPERM;
    if (a->prompt) return -C3_EAGAIN;       /* before the focus: the prompt may have it */
    if (!a->focused || a->dialog || a->frameless || a->trusted) return -C3_EPERM;
    if (!p->fresh || now_ms - p->ms > FS_PRESS_MS) return -C3_EPERM;
    return 0;
}

bool fs_hint_again(bool foreign, uint32_t idle_ms) { return foreign && idle_ms >= FS_IDLE_MS; }

void fs_hint_rect(int screen_w, int *x, int *y, int *w, int *h)
{
    *w = gfx_text_width(GFX_BODY, before) + ICON12 + gfx_text_width(GFX_BODY, after) + 2 * (HINT_PAD + HINT_BORDER);
    *x = (screen_w - *w) / 2;
    *y = HINT_Y;
    *h = HINT_H;
}

void fs_hint_draw(struct gfx_surface *s, int screen_w)
{
    int x, y, w, h;
    fs_hint_rect(screen_w, &x, &y, &w, &h);
    gfx_fill(s, x, y, w, h, HINT_LINE);
    gfx_fill(s, x + HINT_BORDER, y + HINT_BORDER, w - 2 * HINT_BORDER, h - 2 * HINT_BORDER, HINT_BG);
    int tx = x + HINT_BORDER + HINT_PAD, ty = y + (h - gfx_font_height(GFX_BODY)) / 2;
    tx += gfx_text(s, GFX_BODY, tx, ty, before, HINT_INK);
    icon12(s, "leader", tx, y + (h - ICON12) / 2, HINT_INK);
    gfx_text(s, GFX_BODY, tx + ICON12, ty, after, HINT_INK);
}
