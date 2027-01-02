/* winscale.c - windows at an interface size: see include/winscale.h and docs/graphics/ui-scale.md, "Windows". */
#include "winscale.h"
#include "gfx.h"
#include "win_scale.h"

int winscale_setting(int value) { return value == 90 || value == 125 || value == 150 ? value : 100; }

int winscale_effective(int value, int screen_w, int screen_h, int now)
{
    int p = winscale_setting(value);
    if (p == 100) return p;                                 /* what every screen has always had */
    bool fits = winscale_logical(screen_w, p) >= WINSCALE_MIN_W && winscale_logical(screen_h, p) >= WINSCALE_MIN_H;
    return fits ? p : now;
}

int winscale_of_window(uint32_t flags, int effective) { return flags & C3_WIN_F_REAL_PIXELS ? effective : 100; }

void winscale_client(int lw, int lh, int percent, int *w, int *h)
{
    *w = gfx_px(lw, percent);
    *h = gfx_px(lh, percent);
}

bool winscale_damage(int x, int y, int ww, int hh, int percent, int w, int h, struct winscale_rect *out)
{
    struct winscale_rect r = { gfx_px_floor(x, percent), gfx_px_floor(y, percent),
                               gfx_px_ceil(x + ww, percent), gfx_px_ceil(y + hh, percent) };
    if (r.x0 < 0) r.x0 = 0;
    if (r.y0 < 0) r.y0 = 0;
    if (r.x1 > w) r.x1 = w;
    if (r.y1 > h) r.y1 = h;
    *out = r;
    return ww > 0 && hh > 0 && r.x1 > r.x0 && r.y1 > r.y0;
}

int winscale_pointer(int p, int percent) { return gfx_unpx(p, percent); }
