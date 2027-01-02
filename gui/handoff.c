/* handoff.c - handing data from one app to another (include/handoff.h, docs/apps/handoff.md; gui/handoff_server.h).
 *
 * The sheet is part of the display server, like the administrator dialog: the sender cannot draw over it, word it
 * or answer it, and injected input is dropped while it is up. It is answered later: the sender's call does not wait
 * and learns nothing of the answer. All state is guarded by the display server's lock. */
#include "handoff_server.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "gui_session.h"
#include "kernel.h"
#include "settings.h"
#include "uitheme.h"
#include "win.h"
#include <string.h>

void  win_px_free(void *px, size_t bytes);      /* proc/sys_c3.c */

#define SLOTS       4               /* apps with an item waiting at one time */
#define ARM_MS      400u            /* input this soon after the sheet opened was meant for what was there before */

struct slot { bool used; char app[C3_HANDOFF_APP_MAX]; uint32_t since; struct handoff_item item; };
static struct slot slots[SLOTS];

static struct {
    bool up;
    int n, sel;
    uint32_t since;
    struct handoff_name source, to[HANDOFF_CHOICES];
    struct handoff_item item;
} sheet;

static uint32_t now_ms(void) { return (uint32_t)(platform_time_us() / 1000u); }

void handoff_item_release(struct handoff_item *it)
{
    if (it->data) win_px_free(it->data, it->bytes);
    if (it->file.ops && it->file.ops->close) it->file.ops->close(it->file.obj);
    it->data = NULL;
    it->file.ops = NULL;
}

static void slot_drop(struct slot *s)
{
    handoff_item_release(&s->item);
    s->used = false;
}

static void expire(void)
{
    for (struct slot *s = slots; s < slots + SLOTS; s++)
        if (s->used && now_ms() - s->since >= C3_HANDOFF_EXPIRY_S * 1000u) slot_drop(s);
}

static struct slot *find(const char *app, int uid)
{
    for (struct slot *s = slots; s < slots + SLOTS; s++)
        if (s->used && s->item.uid == uid && !strcmp(s->app, app)) return s;
    return NULL;
}

static struct slot *free_slot(void)
{
    for (struct slot *s = slots; s < slots + SLOTS; s++)
        if (!s->used) return s;
    return NULL;
}

static void put(struct slot *s, const char *app, const struct handoff_item *it)
{
    s->used = true;
    strlcpy(s->app, app, sizeof(s->app));
    s->since = now_ms();
    s->item = *it;
}

/* 0, or -EBUSY: something already waits for the app, or for too many apps */
static int queue(const char *app, const struct handoff_item *it)
{
    expire();
    struct slot *s = find(app, it->uid) ? NULL : free_slot();
    if (!s) return -C3_EBUSY;
    put(s, app, it);
    return 0;
}

int win_handoff_post(struct handoff_item *it, const struct handoff_name *source, const struct handoff_name *to,
                     int n, bool ask)
{
    gui_lock();
    int r = 0;
    bool deliver = false;
    int uid = it->uid;
    if (session_state() != SESSION_ACTIVE || session_shield()) r = -C3_EPERM;
    else if (gui_trusted_prompt_showing()) r = -C3_EBUSY;
    else if (!ask) {
        r = queue(to[0].id, it);
        deliver = !r;
    } else {
        expire();
        if (n == 1 && find(to[0].id, it->uid)) r = -C3_EBUSY;
        else {
            sheet.up = true;
            sheet.n = n < HANDOFF_CHOICES ? n : HANDOFF_CHOICES;
            sheet.sel = 0;
            sheet.since = now_ms();
            sheet.source = *source;
            memcpy(sheet.to, to, (size_t)sheet.n * sizeof(*to));
            sheet.item = *it;
            gui_modal_opened();
            gui_redraw();
        }
    }
    gui_unlock();
    if (deliver) handoff_host_deliver(to[0].id, uid);   /* starting a program is not done under the lock */
    return r;
}

int win_handoff_take(const char *app, int uid, uint32_t max, struct handoff_item *out)
{
    gui_lock();
    expire();
    int r = 0;
    struct slot *s = find(app, uid);
    if (session_state() != SESSION_ACTIVE) r = -C3_EPERM;
    else if (!s) r = -C3_ENOENT;
    else {
        *out = s->item;
        if (s->item.data && s->item.bytes > max) {
            r = -C3_ERANGE;
            out->data = NULL;
            out->file.ops = NULL;
        } else s->used = false;
    }
    gui_unlock();
    return r;
}

void win_handoff_put_back(const char *app, struct handoff_item *it)
{
    gui_lock();
    struct slot *s = find(app, it->uid) ? NULL : free_slot();
    if (s) put(s, app, it);
    else handoff_item_release(it);
    gui_unlock();
}

/* ---- the sheet ---- */
bool handoff_sheet_up(void) { return sheet.up; }

static void close_sheet(void)
{
    sheet.up = false;
    gui_modal_closed();
    gui_redraw();
}

static void answer(bool send)
{
    if (send && now_ms() - sheet.since < ARM_MS) return;
    struct handoff_item it = sheet.item;
    char app[C3_HANDOFF_APP_MAX];
    strlcpy(app, sheet.to[sheet.sel].id, sizeof(app));
    int uid = it.uid;
    close_sheet();
    if (send && !queue(app, &it)) handoff_host_deliver(app, uid);
    else handoff_item_release(&it);
}

void handoff_sheet_key(uint32_t key)
{
    if (!sheet.up) return;
    if (key == WK_ESC) answer(false);
    else if (key == WK_ENTER) answer(true);
    else if (key == WK_UP && sheet.sel > 0) sheet.sel--;
    else if (key == WK_DOWN && sheet.sel + 1 < sheet.n) sheet.sel++;
    if (sheet.up) gui_redraw();
}

#define W           360
#define PAD         8
#define ROW_H       24
#define GAP         4
#define BTN_PAD     11
#define EDGE        (UI_DS_BORDER + PAD)

struct rect { int x, y, w, h; };
struct layout { struct rect box, row, cancel, go; };

static const char *verb(void) { return sheet.item.verb == C3_HANDOFF_ADD ? "Add" : "Open"; }

static void layout(struct layout *l)
{
    int sw, sh;
    win_screen_size(&sw, &sh);
    int h = UI_TITLE_H + PAD + 2 * UI_DS_LINE_H + GAP + sheet.n * ROW_H + PAD + UI_BTN_H + EDGE;
    l->box = (struct rect){ (sw - W) / 2, (sh - h) / 2, W, h };
    l->row = (struct rect){ l->box.x + EDGE, l->box.y + UI_TITLE_H + PAD + 2 * UI_DS_LINE_H + GAP, W - 2 * EDGE, ROW_H };
    int by = l->box.y + h - EDGE - UI_BTN_H;
    int gw = gfx_text_width(GFX_SMALL, verb()) + 2 * BTN_PAD, cw = gfx_text_width(GFX_SMALL, "Cancel") + 2 * BTN_PAD;
    l->go = (struct rect){ l->box.x + W - EDGE - gw, by, gw, UI_BTN_H };
    l->cancel = (struct rect){ l->go.x - GAP - cw, by, cw, UI_BTN_H };
}

static bool in_rect(const struct rect *r, int x, int y) { return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h; }

void handoff_sheet_click(int x, int y)
{
    struct layout l;
    if (!sheet.up) return;
    layout(&l);
    if (in_rect(&l.cancel, x, y)) answer(false);
    else if (in_rect(&l.go, x, y)) answer(true);
    else if (x >= l.row.x && x < l.row.x + l.row.w && y >= l.row.y && y < l.row.y + sheet.n * ROW_H)
        sheet.sel = (y - l.row.y) / ROW_H;
    if (sheet.up) gui_redraw();
}

#define DS(n) (dk ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)

static void button(struct gfx_surface *s, const struct rect *r, const char *label, uint32_t bg, uint32_t line, uint32_t fg)
{
    gfx_rrect(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, bg);
    gfx_rrect_border(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, UI_DS_BORDER, line);
    gfx_text(s, GFX_SMALL, r->x + (r->w - gfx_text_width(GFX_SMALL, label)) / 2, r->y + (r->h - gfx_font_height(GFX_SMALL)) / 2, label, fg);
}

void handoff_sheet_draw(struct gfx_surface *s)
{
    struct layout l;
    if (!sheet.up) return;
    layout(&l);
    bool dk = setting_get_int("ui.dark", 0) != 0;
    uint32_t accent = 0xFF000000u | setting_accent_rgb();
    const struct rect *b = &l.box;
    gfx_rrect(s, b->x, b->y, b->w, b->h, UI_DS_RADIUS, DS(SURFACE));
    gfx_rrect(s, b->x, b->y + UI_TITLE_H, b->w, b->h - UI_TITLE_H, UI_DS_RADIUS, DS(BG));
    gfx_fill(s, b->x, b->y + UI_TITLE_H, b->w, UI_DS_RADIUS, DS(BG));
    gfx_fill(s, b->x, b->y + UI_TITLE_H - 1, b->w, 1, DS(LINE));
    const char *title = verb();
    gfx_text(s, UI_FONT_BAR, b->x + (b->w - gfx_text_width(UI_FONT_BAR, title)) / 2,
             b->y + (UI_TITLE_H - gfx_font_height(UI_FONT_BAR)) / 2, title, DS(TEXT));
    gfx_rrect_border(s, b->x, b->y, b->w, b->h, UI_DS_RADIUS, UI_DS_BORDER, gui_accent_line());

    char from[64], what[96];
    ksnprintf(from, sizeof(from), "From %s", sheet.source.name);
    ksnprintf(what, sizeof(what), sheet.item.verb == C3_HANDOFF_ADD ? "Add %s to:" : "Open %s in:", sheet.item.type);
    int y = b->y + UI_TITLE_H + PAD;
    gfx_text(s, GFX_BOLD, b->x + EDGE, y, from, DS(TEXT));
    gfx_text(s, GFX_BODY, b->x + EDGE, y + UI_DS_LINE_H, what, DS(DIM));
    for (int i = 0; i < sheet.n; i++) {
        int ry = l.row.y + i * ROW_H;
        if (i == sheet.sel) gfx_rrect(s, l.row.x, ry, l.row.w, ROW_H, UI_DS_RADIUS, accent);
        gfx_text(s, GFX_BODY, l.row.x + PAD, ry + (ROW_H - gfx_font_height(GFX_BODY)) / 2, sheet.to[i].name,
                 i == sheet.sel ? DS(ON_ACCENT) : DS(TEXT));
    }
    button(s, &l.cancel, "Cancel", DS(SURFACE), DS(LINE), DS(TEXT));
    button(s, &l.go, verb(), accent, accent, DS(ON_ACCENT));
}

void handoff_tick(void)
{
    expire();
}

void handoff_session_changed(void)
{
    if (sheet.up) {
        handoff_item_release(&sheet.item);
        close_sheet();
    }
    for (struct slot *s = slots; s < slots + SLOTS; s++)
        if (s->used) slot_drop(s);
}
