/* A sheet that draws one of everything the drawing library has, in logical pixels: the sample pictures of the
 * interface sizes (tools/ui-scale-test.sh) and the test that 100 % is the identity. */
#pragma once
#include <string.h>
#include "gfx.h"
#include "icons.h"
#include "appicon.h"

#define SHEET_W 640
#define SHEET_H 400

static inline void draw_sheet(struct gfx_surface *s)
{
    static const char *const FACE[] = { "Body 13", "Bold 13", "Small 12", "Large 26", "SemiBold 12" };
    static const char *const ICON[] = { "logo", "gear", "files", "edit", "net", "bell", "lock", "power", "up", "apps" };
    const uint32_t bg = GFX_RGB(43, 48, 59), fg = GFX_RGB(192, 197, 206), line = GFX_RGB(76, 86, 106),
                   pink = GFX_RGB(201, 143, 176), teal = GFX_RGB(143, 188, 187);
    gfx_fill(s, 0, 0, SHEET_W, SHEET_H, bg);      /* not gfx_clear, which ignores a clip */
    int y = 8;
    for (int f = 0; f < GFX_FONT_COUNT; f++) {
        gfx_text(s, f, 8, y, FACE[f], teal);
        gfx_text(s, f, 8 + 12 * gfx_font_advance(f), y, "Il1O0 MWmw gjpqy 3.14 {}[]", fg);
        y += gfx_font_height(f) + 2;
    }
    /* the widest glyphs of the small faces, which are condensed at 125 % */
    gfx_text(s, GFX_SMALL, 360, 8, "WWW MMM mmm @@ %% WMm@%", fg);
    gfx_text(s, GFX_SEMIBOLD, 360, 26, "WWW MMM mmm @@ %% WMm@%", fg);
    gfx_text(s, GFX_BODY, 8, y, "Vietnamese: \xe1\xbb\x86 \xe1\xbb\xa9 \xc4\x91 \xc6\xa1 \xe1\xba\xaf", fg);
    y += 22;
    /* a terminal's box: the lines of neighbouring cells join */
    gfx_text(s, GFX_BODY, 8, y, "\xe2\x94\x8c\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\xac\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x90 \xe2\x96\x88\xe2\x96\x88\xe2\x96\x93\xe2\x96\x92\xe2\x96\x91", fg);
    gfx_text(s, GFX_BODY, 8, y + 20, "\xe2\x94\x82 a \xe2\x94\x82 b \xe2\x94\x82", fg);
    gfx_text(s, GFX_BODY, 8, y + 40, "\xe2\x94\x94\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\xb4\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x98", fg);
    /* rows 24 high with 1 px lines between, as in a panel */
    gfx_rrect_border(s, 200, y, 200, 76, 0, 1, line);
    for (int i = 0; i < 3; i++) {
        gfx_text(s, GFX_BODY, 208, y + 3 + i * 25, "Label", fg);
        gfx_text(s, GFX_BODY, 392 - gfx_text_width(GFX_BODY, "value"), y + 3 + i * 25, "value", fg);
        if (i) gfx_fill(s, 201, y + i * 25, 198, 1, line);
    }
    /* radii, borders, shadow, gradient, lines */
    gfx_shadow(s, 416, y + 4, 96, 56, 4, 8, 3, GFX_RGBA(0, 0, 0, 160));
    gfx_rrect(s, 416, y + 4, 96, 56, 4, GFX_RGB(59, 66, 82));
    gfx_rrect_border(s, 416, y + 4, 96, 56, 4, 1, pink);
    gfx_rrect(s, 424, y + 14, 56, 20, 4, pink);
    gfx_text(s, GFX_SMALL, 434, y + 15, "Button", bg);
    gfx_rrect_border(s, 424, y + 40, 14, 14, 3, 1, fg);
    gfx_rrect(s, 444, y + 40, 30, 14, 7, teal);
    gfx_gradient_v(s, 528, y + 4, 48, 56, pink, teal);
    gfx_line(s, 584, y + 8, 624, y + 56, 1, fg);
    gfx_line(s, 600, y + 8, 632, y + 24, 2, fg);
    for (int i = 0; i < 8; i++) gfx_cells(s, 528 + i * 6, y + 66, 5, 10, teal);
    y += 90;
    /* icons of every size, the app icons, and a clip */
    for (int i = 0; i < 10; i++) {
        icon12(s, ICON[i], 8 + i * 20, y, fg);
        icon10(s, ICON[i], 8 + i * 20, y + 20, fg);
    }
    icon_draw(s, ICON20, "files", 220, y, fg);
    icon_draw(s, ICON28, "files", 248, y, fg);
    icon_draw(s, ICON36, "files", 284, y, fg);
    icon_draw(s, ICON20, "logo", 328, y, pink);
    icon_draw(s, ICON28, "logo", 356, y, pink);
    static const char *const APP[] = { "explorer", "terminal", "prefs", "taskmgr" };
    static const int SIZE[] = { 16, 32, 64 };
    int x = 8;
    y += 44;
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < 4; i++, x += SIZE[k] + 8)
            appicon_draw(s, x, y + (64 - SIZE[k]) / 2, SIZE[k], appicon_builtin(APP[i]), APPICON_BYTES, APP[i], APP[i]);
    gfx_clip(s, x + 8, y + 8, 80, 30);
    gfx_fill(s, x, y, 120, 64, line);
    gfx_text(s, GFX_LARGE, x, y + 4, "Clipped", fg);
    gfx_clip_reset(s);
}
