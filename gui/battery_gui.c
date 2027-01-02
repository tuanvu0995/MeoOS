/* The battery of the top bar: see battery_gui.h. It only shows what the platform last read. */
#include "kernel.h"
#include "power.h"
#include "uitheme.h"
#include "battery_gui.h"

#define DS(n) (dark ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)
#define PAD       8
#define BODY_W    18            /* the drawn battery, without its tip */
#define BODY_H    9
#define TIP_W     2
#define GAP       6
#define ROW_H     24
#define ROWS      4
#define PAD_Y     4
#define PAD_X     (UI_DS_BORDER + 8)

/* the block is as wide as its widest figure, so that a change never moves the bar */
static int figure_w(void) { return gfx_text_width(GFX_SMALL, "100%"); }

int battery_gui_width(void)
{
    struct power_info p;
    return platform_power_info(&p) ? PAD + BODY_W + TIP_W + GAP + figure_w() + PAD : 0;
}

void battery_gui_draw(struct gfx_surface *s, int x, int h, bool dark, bool lit)
{
    struct power_info p;
    if (!platform_power_info(&p)) return;
    if (lit) gfx_fill(s, x, 0, battery_gui_width(), h, DS(HOVER));
    int bx = x + PAD, by = (h - BODY_H) / 2;
    uint32_t c = DS(TEXT);
    gfx_fill(s, bx, by, BODY_W, 1, c);
    gfx_fill(s, bx, by + BODY_H - 1, BODY_W, 1, c);
    gfx_fill(s, bx, by, 1, BODY_H, c);
    gfx_fill(s, bx + BODY_W - 1, by, 1, BODY_H, c);
    gfx_fill(s, bx + BODY_W, by + 3, TIP_W, BODY_H - 6, c);
    int level = (p.percent * (BODY_W - 4) + 50) / 100;
    uint32_t fill = p.state == BAT_CHARGING ? UI_DS_GREEN : p.percent <= 10 ? DS(TEXT_RED) : c;
    gfx_fill(s, bx + 2, by + 2, level, BODY_H - 4, fill);
    char text[8];
    ksnprintf(text, sizeof(text), "%u%%", p.percent);
    gfx_text(s, GFX_SMALL, bx + BODY_W + TIP_W + GAP, (h - gfx_font_height(GFX_SMALL) + 1) / 2, text, c);
}

int battery_popup_height(void) { return 2 * PAD_Y + ROWS * ROW_H + UI_DS_BORDER; }

static void row(struct gfx_surface *s, int x, int y, const char *label, const char *value, uint32_t color)
{
    int ty = y + (ROW_H - gfx_font_height(GFX_SMALL) + 1) / 2;
    gfx_text(s, GFX_SMALL, x + PAD_X, ty, label, color);
    gfx_text(s, GFX_SMALL, x + BATTERY_POPUP_W - PAD_X - gfx_text_width(GFX_SMALL, value), ty, value, color);
}

void battery_popup_draw(struct gfx_surface *s, int x, int y, bool dark)
{
    struct power_info p;
    if (!platform_power_info(&p)) return;
    static const char *const states[] = { "Battery state", "On battery", "Charging", "Fully charged", "Not charging" };
    char value[24];
    y += PAD_Y;
    ksnprintf(value, sizeof(value), "%u%%", p.percent);
    row(s, x, y, "Battery", value, DS(TEXT));
    value[0] = 0;
    if (p.minutes)
        ksnprintf(value, sizeof(value), "%u h %02u %s", p.minutes / 60, p.minutes % 60,
                  p.state == BAT_CHARGING ? "to full" : "left");
    row(s, x, y + ROW_H, states[p.state <= BAT_IDLE ? p.state : BAT_UNKNOWN], value, DS(DIM));
    if (p.health) ksnprintf(value, sizeof(value), "%u%% of new", p.health);
    else strlcpy(value, "not known", sizeof(value));
    row(s, x, y + 2 * ROW_H, "Health", value, DS(DIM));
    if (p.cycles) ksnprintf(value, sizeof(value), "%u", p.cycles);
    else strlcpy(value, "not known", sizeof(value));
    row(s, x, y + 3 * ROW_H, "Cycles", value, DS(DIM));
}

bool battery_gui_tick(void)
{
    static uint32_t seen;
    struct power_info p;
    uint32_t now = platform_power_info(&p) ? p.changes + 1 : 0;
    bool changed = now != seen;
    seen = now;
    return changed;
}
