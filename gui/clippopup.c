/* The clipboard history popup (gui/clippopup.h; docs/ui/text-input.md, "Clipboard history"). */
#include "clippopup.h"
#include "cliphistory.h"
#include "clipboard.h"
#include "icons.h"
#include "uitheme.h"
#include "win.h"
#include "kernel.h"
#include "monocypher.h"     /* crypto_wipe() */
#include <string.h>

#define PANEL_W     400
#define ROWS_MAX    12                                      /* then the list scrolls */
#define ROW_H       UI_DS_ROW_H
#define HEAD_H      (UI_DS_CTRL_H + 2 * UI_DS_SP2)
#define SEP_H       (2 * UI_DS_MENU_PAD_Y + UI_DS_BORDER)   /* between the pinned entries and the rest */
#define EMPTY_H     (80 - 2 * UI_DS_MENU_PAD_Y)            /* 80 with the margins above and below */
#define PAD         UI_DS_ROW_PAD
#define ICON_COL    20                                      /* the click target of the pin and of the cross */
#define PIN_CX      43                                      /* their centres, from the panel's right edge */
#define REMOVE_CX   15
#define CLEAR_LABEL "Clear all"
#define DS(n)       (dark ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)

/* Where everything is, worked out from the history each time: it can change under an open popup */
struct layout {
    int x, y, h;                /* the panel; its width is PANEL_W */
    int rows_y;                 /* top of the first row */
    int count, visible;         /* entries, and rows on screen */
    int pinned;                 /* the first `pinned` entries are pinned */
    int btn_x, btn_y, btn_w;    /* "Clear all" */
};

static struct {
    bool up, clear_hot;
    int screen_w, screen_h, target;
    int first;                  /* index of the entry in the top row */
    uint32_t sel;               /* id of the selected entry, 0: none */
} st;

static void layout(struct layout *l)
{
    struct cliph_item it;
    l->count = cliph_count();
    for (l->pinned = 0; cliph_get(l->pinned, &it) && it.pinned; l->pinned++) {}
    int sep = l->pinned > 0 && l->pinned < l->count ? SEP_H : 0;
    int chrome = 2 * UI_DS_BORDER + HEAD_H + UI_DS_BORDER + 2 * UI_DS_MENU_PAD_Y + sep;
    int top = st.screen_h / 5;
    int fit = (st.screen_h - top - UI_DS_BAR_H - chrome) / ROW_H;
    l->visible = l->count < ROWS_MAX ? l->count : ROWS_MAX;
    if (l->visible > fit) l->visible = fit > 1 ? fit : 1;
    l->h = chrome + (l->count ? l->visible * ROW_H : EMPTY_H);
    l->x = (st.screen_w - PANEL_W) / 2;
    l->y = top;                                             /* fixed: it does not move as entries go */
    l->rows_y = l->y + UI_DS_BORDER + HEAD_H + UI_DS_BORDER + UI_DS_MENU_PAD_Y;
    l->btn_w = gfx_text_width(GFX_SMALL, CLEAR_LABEL) + 2 * (UI_DS_BTN_PAD + UI_DS_BORDER);
    l->btn_x = l->x + PANEL_W - UI_DS_BORDER - PAD - l->btn_w;
    l->btn_y = l->y + UI_DS_BORDER + UI_DS_SP2;
    if (st.first > l->count - l->visible) st.first = l->count - l->visible;
    if (st.first < 0) st.first = 0;
}

/* The top of the row of entry `i`, which must be one of the visible ones */
static int row_y(const struct layout *l, int i)
{
    bool below_sep = l->pinned > st.first && i >= l->pinned;    /* the line is drawn only if a pinned row is */
    return l->rows_y + (i - st.first) * ROW_H + (below_sep ? SEP_H : 0);
}

/* The index of the entry at (x, y), or -1 */
static int row_at(const struct layout *l, int x, int y)
{
    if (x < l->x + UI_DS_BORDER || x >= l->x + PANEL_W - UI_DS_BORDER) return -1;
    for (int i = st.first; i < st.first + l->visible; i++)
        if (y >= row_y(l, i) && y < row_y(l, i) + ROW_H) return i;
    return -1;
}

/* The index of the selected entry. An entry that is gone gives the selection to the newest one. */
static int selected(void)
{
    struct cliph_item it;
    for (int i = 0; cliph_get(i, &it); i++)
        if (it.id == st.sel) return i;
    st.sel = cliph_get(0, &it) ? it.id : 0;
    return st.sel ? 0 : -1;
}

static void select_index(int i)
{
    struct cliph_item it;
    struct layout l;
    layout(&l);
    if (i >= l.count) i = l.count - 1;
    if (i < 0) i = 0;
    st.sel = cliph_get(i, &it) ? it.id : 0;
    if (i < st.first) st.first = i;
    if (i >= st.first + l.visible) st.first = i - l.visible + 1;
}

void clippop_open(int screen_w, int screen_h, int target)
{
    memset(&st, 0, sizeof(st));
    st.up = true;
    st.screen_w = screen_w;
    st.screen_h = screen_h;
    st.target = target;
    selected();                                             /* the first: a pinned one, else the newest */
}

void clippop_close(void) { st.up = false; st.sel = 0; }
bool clippop_up(void) { return st.up; }
int  clippop_target(void) { return st.target; }

bool clippop_bounds(struct display_rect *out)
{
    if (!st.up) return false;
    struct layout l;
    layout(&l);
    *out = (struct display_rect){ l.x, l.y, l.x + PANEL_W, l.y + l.h };
    return true;
}

static enum clippop_result paste(uint32_t id)
{
    struct cliph_item it;
    if (!cliph_find(id, &it) || clip_put(CLIP_TEXT, it.data, it.len)) return CLIPPOP_SAME;
    clippop_close();
    return CLIPPOP_PASTE;
}

static enum clippop_result toggle_pin(uint32_t id)
{
    struct cliph_item it;
    if (!cliph_find(id, &it) || !cliph_set_pinned(id, !it.pinned)) return CLIPPOP_SAME;
    st.sel = id;
    select_index(selected());                               /* it moved: keep it in sight */
    return CLIPPOP_REDRAW;
}

static enum clippop_result remove_entry(uint32_t id)
{
    int at = selected();
    bool was_selected = st.sel == id;
    if (!cliph_remove(id)) return CLIPPOP_SAME;
    if (was_selected) select_index(at);                     /* the one that moved up into its place */
    return CLIPPOP_REDRAW;
}

enum clippop_result clippop_key(uint32_t key, uint32_t ch, bool repeat)
{
    if (key == WK_UP || key == WK_DOWN) {
        int at = selected();
        if (at < 0) return CLIPPOP_SAME;
        select_index(at + (key == WK_UP ? -1 : 1));
        return CLIPPOP_REDRAW;
    }
    if (repeat) return CLIPPOP_SAME;
    if (key == WK_ESC) { clippop_close(); return CLIPPOP_CLOSED; }
    if (selected() < 0) return CLIPPOP_SAME;
    if (key == WK_ENTER) return paste(st.sel);
    if (key == WK_DELETE || key == WK_BACKSPACE) return remove_entry(st.sel);
    if (ch == 'p' || ch == 'P') return toggle_pin(st.sel);
    return CLIPPOP_SAME;
}

static bool on_clear(const struct layout *l, int x, int y)
{
    return l->count && x >= l->btn_x && x < l->btn_x + l->btn_w && y >= l->btn_y && y < l->btn_y + UI_DS_CTRL_H;
}

enum clippop_result clippop_press(int button, int x, int y)
{
    struct layout l;
    layout(&l);
    if (x < l.x || x >= l.x + PANEL_W || y < l.y || y >= l.y + l.h) { clippop_close(); return CLIPPOP_CLOSED; }
    if (button != 1) return CLIPPOP_SAME;
    if (on_clear(&l, x, y)) {
        cliph_clear();
        clip_clear();
        st.sel = 0;
        return CLIPPOP_REDRAW;
    }
    int i = row_at(&l, x, y);
    struct cliph_item it;
    if (i < 0 || !cliph_get(i, &it)) return CLIPPOP_SAME;
    bool was_selected = it.id == st.sel;
    int remove_x = l.x + PANEL_W - REMOVE_CX - ICON_COL / 2, pin_x = l.x + PANEL_W - PIN_CX - ICON_COL / 2;
    /* an icon acts only where it is shown */
    if (was_selected && x >= remove_x && x < remove_x + ICON_COL) return remove_entry(it.id);
    if ((was_selected || it.pinned) && x >= pin_x && x < pin_x + ICON_COL) return toggle_pin(it.id);
    return paste(it.id);
}

enum clippop_result clippop_move(int x, int y)
{
    struct layout l;
    struct cliph_item it;
    layout(&l);
    bool hot = on_clear(&l, x, y), changed = hot != st.clear_hot;
    st.clear_hot = hot;
    int i = row_at(&l, x, y);
    if (i >= 0 && cliph_get(i, &it) && it.id != st.sel) { st.sel = it.id; changed = true; }
    return changed ? CLIPPOP_REDRAW : CLIPPOP_SAME;
}

enum clippop_result clippop_scroll(int lines)
{
    struct layout l;
    layout(&l);
    int was = st.first;
    st.first -= lines;
    layout(&l);                                             /* keeps it in range */
    return st.first != was ? CLIPPOP_REDRAW : CLIPPOP_SAME;
}

/* The preview of an entry, cut with "..." to at most `width` pixels */
static void draw_preview(struct gfx_surface *s, int x, int y, int width, const char *text, uint32_t color)
{
    if (gfx_text_width(GFX_BODY, text) <= width) { gfx_text(s, GFX_BODY, x, y, text, color); return; }
    int room = width - gfx_text_width(GFX_BODY, "..."), n = 0;
    const char *end = text + strlen(text);
    while (text + n < end) {
        uint32_t cp;
        int k = gfx_utf8_next(text + n, end, &cp);
        if (gfx_text_width_n(GFX_BODY, text, n + k) > room) break;
        n += k;
    }
    gfx_text_n(s, GFX_BODY, x, y, text, n, color);
    gfx_text(s, GFX_BODY, x + gfx_text_width_n(GFX_BODY, text, n), y, "...", color);
}

static void draw_row(struct gfx_surface *s, const struct layout *l, int i, bool dark)
{
    struct cliph_item it;
    if (!cliph_get(i, &it)) return;
    bool on = it.id == st.sel;
    int x = l->x + UI_DS_BORDER, y = row_y(l, i), w = PANEL_W - 2 * UI_DS_BORDER;
    uint32_t fg = on ? DS(ON_ACCENT) : DS(TEXT), dim = on ? DS(ON_ACCENT) : DS(DIM);
    if (on) gfx_fill(s, x, y, w, ROW_H, UI_DS_PINK);
    int panel_r = l->x + PANEL_W, icon_y = y + (ROW_H - ICON12) / 2;
    int pin_x = panel_r - PIN_CX - ICON_COL / 2;
    if (on || it.pinned) icon12(s, "pin", panel_r - PIN_CX - ICON12 / 2, icon_y, on ? fg : dim);
    if (on) icon12(s, "close", panel_r - REMOVE_CX - ICON12 / 2, icon_y, fg);

    char preview[192];
    int lines = cliph_preview(it.data, it.len, preview, sizeof(preview));
    /* the text runs to the right edge, or stops before the icons a row shows */
    int right = on || it.pinned ? pin_x - UI_DS_SP2 : x + w - PAD;
    if (lines > 1) {
        char label[16];                                     /* "12 lines" */
        ksnprintf(label, sizeof(label), "%d lines", lines);
        right -= gfx_text_width(GFX_SMALL, label);
        gfx_text(s, GFX_SMALL, right, y + (ROW_H - gfx_font_height(GFX_SMALL)) / 2, label, dim);
        right -= PAD;
    }
    draw_preview(s, x + PAD, y + (ROW_H - gfx_font_height(GFX_BODY)) / 2, right - x - PAD, preview, fg);
    crypto_wipe(preview, sizeof(preview));
}

void clippop_draw(struct gfx_surface *s, bool dark)
{
    if (!st.up) return;
    struct layout l;
    layout(&l);
    selected();
    int in = l.x + UI_DS_BORDER, iw = PANEL_W - 2 * UI_DS_BORDER;
    int fh = gfx_font_height(GFX_BODY), head_fh = gfx_font_height(GFX_SMALL);
    /* a flat box with a 1 px line around it, as the menus */
    gfx_fill(s, l.x, l.y, PANEL_W, l.h, DS(LINE));
    gfx_fill(s, in, l.y + UI_DS_BORDER, iw, l.h - 2 * UI_DS_BORDER, DS(BAR_BG));
    gfx_fill(s, in, l.y + UI_DS_BORDER, iw, HEAD_H, DS(SURFACE));
    gfx_fill(s, in, l.y + UI_DS_BORDER + HEAD_H, iw, UI_DS_BORDER, DS(LINE));
    gfx_text(s, GFX_SMALL, in + PAD, l.y + UI_DS_BORDER + (HEAD_H - head_fh) / 2, "Clipboard", DS(TEXT));
    gfx_rrect(s, l.btn_x, l.btn_y, l.btn_w, UI_DS_CTRL_H, UI_DS_RADIUS, l.count && st.clear_hot ? DS(HOVER) : DS(SURFACE));
    gfx_rrect_border(s, l.btn_x, l.btn_y, l.btn_w, UI_DS_CTRL_H, UI_DS_RADIUS, UI_DS_BORDER, DS(LINE));
    gfx_text(s, GFX_SMALL, l.btn_x + UI_DS_BTN_PAD + UI_DS_BORDER, l.btn_y + (UI_DS_CTRL_H - head_fh) / 2, CLEAR_LABEL, l.count ? DS(TEXT) : DS(DISABLED));
    if (!l.count) {
        const char *empty = "Nothing copied";
        gfx_text(s, GFX_BODY, l.x + (PANEL_W - gfx_text_width(GFX_BODY, empty)) / 2, l.rows_y + (EMPTY_H - fh) / 2, empty, DS(DIM));
        return;
    }
    for (int i = st.first; i < st.first + l.visible; i++) draw_row(s, &l, i, dark);
    if (l.pinned > st.first && l.pinned < st.first + l.visible)
        gfx_fill(s, l.x, row_y(&l, l.pinned) - SEP_H + UI_DS_MENU_PAD_Y, PANEL_W, UI_DS_BORDER, DS(LINE));
    if (l.count > l.visible) {                              /* a thumb in the right padding */
        int track = l.visible * ROW_H, thumb = track * l.visible / l.count;
        gfx_rrect(s, l.x + PANEL_W - UI_DS_BORDER - UI_DS_SCROLL_THUMB - 1, l.rows_y + (track - thumb) * st.first / (l.count - l.visible),
                  UI_DS_SCROLL_THUMB, thumb, UI_DS_SCROLL_THUMB / 2, DS(LINE));
    }
}
