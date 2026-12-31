/* The Bluetooth control of the bar: see bt_gui.h. It shows the service's last status (kernel/bluetooth.c), taken
 * again only when its version moves, and sends the requests of the popup; nothing here waits for the adapter. */
#include "kernel.h"
#include "bt_gui.h"
#include "bt_service.h"
#include "string.h"
#include "uitheme.h"
#include "icons.h"

#define DS(n) (dark ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)

#define PAD_Y       4               /* above the first row and below the last */
#define PAD_X       (UI_DS_BORDER + 8)  /* from the popup's outer edge: the border and 8 px */
#define SEP_H       9               /* a 1 px line with 4 px above and below */
#define HEAD_H      28
#define CAPTION_H   20
#define ROW_H       24

static struct c3_bt_status st;
static uint32_t seen;
static bool fresh;

bool bt_gui_tick(void)
{
    uint32_t v = bluetooth_version();
    if (fresh && v == seen) return false;
    bluetooth_status(&st);
    fresh = true;
    seen = st.version;
    return true;
}

bool bt_gui_present(void) { return st.state != C3_BT_NONE; }

const char *bt_cell_icon(bool *off)
{
    *off = st.state == C3_BT_OFF;
    for (unsigned i = 0; !*off && i < st.ndevices; i++)
        if (st.devices[i].state == C3_BT_CONNECTED) return "btdev";
    return "bt";
}

/* Where the parts of the popup are, for its top at y. -1: not shown. */
struct places { int head_y, caption_y, rows_y, note_y, settings_y, h; };

static void places(struct places *p, int y)
{
    int at = y + PAD_Y;
    p->head_y = at, at += HEAD_H + SEP_H;
    p->caption_y = p->rows_y = p->note_y = -1;
    if (st.state == C3_BT_ON && st.ndevices) {
        p->caption_y = at, at += CAPTION_H;
        p->rows_y = at, at += st.ndevices * ROW_H + SEP_H;
    } else if (st.state != C3_BT_OFF) {
        p->note_y = at, at += ROW_H + SEP_H;
    }
    p->settings_y = at, at += ROW_H;
    p->h = at + PAD_Y + UI_DS_BORDER - y;
}

int bt_popup_height(void)
{
    struct places p;
    places(&p, 0);
    return p.h;
}

/* ---- input ---- */

int bt_popup_at(int x, int y, int px, int py)
{
    struct places p;
    places(&p, y);
    if (px < x || px >= x + BT_POPUP_W || py < y || py >= y + p.h) return BT_HIT_NONE;
    if (py >= p.head_y && py < p.head_y + HEAD_H)
        return px >= x + BT_POPUP_W - PAD_X - UI_DS_SWITCH_W && px < x + BT_POPUP_W - PAD_X ? BT_HIT_SWITCH : BT_HIT_NONE;
    if (p.rows_y >= 0 && py >= p.rows_y && py < p.rows_y + st.ndevices * ROW_H) return BT_HIT_DEVICE + (py - p.rows_y) / ROW_H;
    if (py >= p.settings_y && py < p.settings_y + ROW_H) return BT_HIT_SETTINGS;
    return BT_HIT_NONE;
}

void bt_popup_press(int hit)
{
    if (hit == BT_HIT_SWITCH) {
        bluetooth_request(st.state == C3_BT_OFF ? C3_BT_POWER_ON : C3_BT_POWER_OFF, NULL);
    } else if (hit >= BT_HIT_DEVICE && hit < BT_HIT_DEVICE + st.ndevices) {
        const struct c3_bt_device *d = &st.devices[hit - BT_HIT_DEVICE];
        bool busy = d->state == C3_BT_CONNECTED || d->state == C3_BT_CONNECTING;
        bluetooth_request(busy ? C3_BT_DISCONNECT : C3_BT_CONNECT, &d->id);
    }
}

/* ---- drawing ---- */

static void separator(struct gfx_surface *s, int x, int above, bool dark)
{
    gfx_fill(s, x + UI_DS_BORDER, above - SEP_H + (SEP_H - UI_DS_BORDER) / 2, BT_POPUP_W - 2 * UI_DS_BORDER, UI_DS_BORDER, DS(LINE));
}

static void text(struct gfx_surface *s, int font, int x, int y, int h, const char *t, uint32_t color)
{
    gfx_text(s, font, x, y + (h - gfx_font_height(font)) / 2, t, color);
}

/* The switch as System Settings draws it: a pill with a 1 px outline, green with the knob on the right when on */
static void draw_switch(struct gfx_surface *s, int x, int y, bool on, bool dark)
{
    int w = UI_DS_SWITCH_W, h = UI_DS_SWITCH_H, b = UI_DS_BORDER, k = UI_DS_SWITCH_KNOB;
    gfx_rrect(s, x, y, w, h, h / 2, DS(LINE));
    gfx_rrect(s, x + b, y + b, w - 2 * b, h - 2 * b, h / 2 - b, on ? UI_DS_GREEN : DS(SURFACE));
    gfx_rrect(s, on ? x + w - b - k : x + b, y + b, k, k, k / 2, on ? DS(ON_ACCENT) : DS(DIM));
}

static const char *const kind_icons[] = { "bt", "keyboard", "mouse", "headphones", "phone" };

/* A paired device: its tile (the accent while connected), its name, and at the right what it is doing */
static void draw_device(struct gfx_surface *s, int x, int y, const struct c3_bt_device *d, bool hot, bool dark)
{
    bool on = d->state == C3_BT_CONNECTED;
    if (hot) gfx_fill(s, x + UI_DS_BORDER, y, BT_POPUP_W - 2 * UI_DS_BORDER, ROW_H, DS(HOVER));
    int tx = x + PAD_X, ty = y + (ROW_H - UI_DS_ICON_TILE) / 2, right = x + BT_POPUP_W - PAD_X;
    gfx_fill(s, tx, ty, UI_DS_ICON_TILE, UI_DS_ICON_TILE, on ? UI_DS_PINK : DS(LINE));
    icon10(s, kind_icons[d->kind < 5 ? d->kind : 0], tx + (UI_DS_ICON_TILE - ICON10) / 2, ty + (UI_DS_ICON_TILE - ICON10) / 2,
           on ? DS(ON_ACCENT) : DS(TEXT));
    const char *note = NULL;
    uint32_t color = DS(DIM);
    int end = right;
    if (d->state == C3_BT_CONNECTING) {
        icon12(s, "close", right - ICON12, y + (ROW_H - ICON12) / 2, DS(TEXT));
        note = "Connecting...";
        end = right - ICON12 - UI_DS_SP4;
    } else if (d->state == C3_BT_UNREACHABLE) {
        note = "Not reachable";
        color = DS(TEXT_RED);
    } else if (hot) {
        note = on ? "Disconnect" : "Connect";
    } else if (on) {
        icon12(s, "tick", right - ICON12, y + (ROW_H - ICON12) / 2, DS(TEXT));
        end = right - ICON12;
    }
    if (note) {
        end -= gfx_text_width(GFX_BODY, note);
        text(s, GFX_BODY, end, y, ROW_H, note, color);
    }
    int lx = tx + UI_DS_ICON_TILE + UI_DS_SP4;
    gfx_clip(s, lx, y, end - UI_DS_SP4 - lx, ROW_H);
    text(s, GFX_BODY, lx, y, ROW_H, d->name, DS(TEXT));
    gfx_clip_reset(s);
}

void bt_popup_draw(struct gfx_surface *s, int x, int y, bool dark, int hot)
{
    struct places p;
    places(&p, y);
    bool on = st.state != C3_BT_OFF;
    text(s, GFX_BOLD, x + PAD_X, p.head_y, HEAD_H, "Bluetooth", DS(TEXT));
    draw_switch(s, x + BT_POPUP_W - PAD_X - UI_DS_SWITCH_W, p.head_y + (HEAD_H - UI_DS_SWITCH_H) / 2, on, dark);
    separator(s, x, p.head_y + HEAD_H + SEP_H, dark);
    if (p.caption_y >= 0) {
        text(s, GFX_SMALL, x + PAD_X, p.caption_y, CAPTION_H, "Devices", DS(DIM));
        for (unsigned i = 0; i < st.ndevices; i++)
            draw_device(s, x, p.rows_y + (int)i * ROW_H, &st.devices[i], hot == BT_HIT_DEVICE + (int)i, dark);
        separator(s, x, p.settings_y, dark);
    } else if (p.note_y >= 0) {
        const char *note = st.state == C3_BT_ON ? "No devices paired" : st.state == C3_BT_FAILED ? "The adapter does not answer" : "Starting...";
        text(s, GFX_BODY, x + PAD_X, p.note_y, ROW_H, note, DS(DIM));
        separator(s, x, p.settings_y, dark);
    }
    if (hot == BT_HIT_SETTINGS) gfx_fill(s, x + UI_DS_BORDER, p.settings_y, BT_POPUP_W - 2 * UI_DS_BORDER, ROW_H, DS(HOVER));
    int tx = x + PAD_X, ty = p.settings_y + (ROW_H - UI_DS_ICON_TILE) / 2;
    icon12(s, "gear", tx + (UI_DS_ICON_TILE - ICON12) / 2, ty + (UI_DS_ICON_TILE - ICON12) / 2, DS(TEXT));
    text(s, GFX_BODY, tx + UI_DS_ICON_TILE + UI_DS_SP4, p.settings_y, ROW_H, "Bluetooth settings...", DS(TEXT));
}
