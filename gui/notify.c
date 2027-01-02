/* Desktop notifications (include/notify.h, docs/ui/notifications.md).
 *
 * Two halves:
 *  - the store: a fixed ring of the last NOTIFY_HISTORY notifications, the queue of live entries
 *    (notify_post_ex), a per-app rate limiter and the mute lookup. Any task may post; ring and queue are only
 *    touched with interrupts off for the time of a few small copies, so posting never waits for the display.
 *    The rules and the queue itself are in gui/notify_core.c.
 *  - the overlay: bell, toasts and history panel, painted by the display server above the
 *    composed scene. Nothing here allocates, and nothing runs per frame while nothing changes. */
#include "c3os.h"
#include "notify.h"
#include "notify_core.h"
#include "gui_session.h"
#include "session.h"
#include "win.h"
#include "settings.h"
#include "uitheme.h"
#include "icons.h"
#include "clock.h"
#ifdef CONFIG_AUDIO
#include "audio.h"
#endif
#include <string.h>

/* ================= store ================= */

static struct notify_item ring[NOTIFY_HISTORY];
static volatile uint32_t seq;           /* notifications ever stored; the newest is ring[(seq - 1) % NOTIFY_HISTORY] */
static volatile uint32_t count;         /* how many of them are still in the history */
static volatile uint32_t change;        /* bumped whenever the store, the live queue or a mute changes */

/* Every change of `change` goes through here: the display server, which looks at it, sleeps until told */
static void changed_now(void)
{
    change++;
    if (gui_wake) gui_wake();
}
static volatile uint32_t ordinary_seq;  /* value of seq after the newest ordinary post: that entry gets the toast */
static struct live_queue live;

#define RATE_SLOTS 8
static struct { char app[NOTIFY_APP_MAX]; bool system; uint32_t start_ms, last_ms; uint8_t n; } rate[RATE_SLOTS];

/* The one place where an app permission plugs in (sandbox: SBX_NOTIFY). */
bool notify_allowed(const char *app)
{
    (void)app;
    return true;
}

/* The two kinds of posters have separate keys of the same length. ':' is not allowed in a name (name_ok), so no
 * system name can produce the key of an installed app, or the other way round. */
_Static_assert(NOTIFY_KEY_MAX <= SETTINGS_KEY_MAX, "mute keys must fit");
void notify_mute_key(char *key, int max, const char *app, bool system)
{
    ksnprintf(key, (size_t)max, "notify.mute%c%s", system ? '.' : ':', app);
}

void notify_shown_name(char *out, int max, const char *app, bool system)
{
    ksnprintf(out, (size_t)max, "%s%s", system ? "" : NOTIFY_APP_PREFIX, app);
}

bool notify_muted(const char *app, bool system)
{
    char key[NOTIFY_KEY_MAX];
    if (!notify_name_ok(app)) return false;
    notify_mute_key(key, sizeof(key), app, system);
    return setting_get_int(key, 0) != 0;
}

int notify_set_muted(const char *app, bool system, bool muted)
{
    char key[NOTIFY_KEY_MAX];
    if (!notify_name_ok(app)) return -1;
    notify_mute_key(key, sizeof(key), app, system);
    if (!muted && !setting_get_int(key, 0)) return 0;           /* do not create an entry just to say "not muted" */
    if (setting_set_int(key, muted ? 1 : 0) < 0) return -1;
    changed_now();
    return 0;
}

/* Called with interrupts off. */
static bool rate_ok(const char *app, bool system, uint32_t now)
{
    int slot = -1, lru = 0;
    for (int i = 0; i < RATE_SLOTS; i++) {
        if (rate[i].system == system && !strcmp(rate[i].app, app)) { slot = i; break; }
        if (rate[i].last_ms < rate[lru].last_ms) lru = i;
    }
    if (slot < 0) {                                             /* new app: take the least recently used slot */
        slot = lru;
        strlcpy(rate[slot].app, app, sizeof(rate[slot].app));
        rate[slot].system = system;
        rate[slot].start_ms = now; rate[slot].n = 0;
    }
    rate[slot].last_ms = now;
    if (now - rate[slot].start_ms >= NOTIFY_RATE_MS) { rate[slot].start_ms = now; rate[slot].n = 0; }
    if (rate[slot].n >= NOTIFY_RATE_BURST) return false;
    rate[slot].n++;
    return true;
}

static const char *const kind_names[NOTIFY_KINDS] = { "info", "success", "warning", "error" };

const char *notify_kind_name(int kind) { return kind_names[notify_kind_ok(kind)]; }

/* Append to the history. Called with interrupts off. */
static void store(const struct notify_item *it)
{
    ring[seq % NOTIFY_HISTORY] = *it;
    seq++;
    if (count < NOTIFY_HISTORY) count++;
    changed_now();
}

/* The notification sound: not in Do Not Disturb, except for an alarm */
static void sound(bool alarm)
{
#ifdef CONFIG_AUDIO
    if (alarm || !setting_get_int(NOTIFY_DND_KEY, 0)) audio_notify_sound();
#else
    (void)alarm;
#endif
}

static int post(const char *app, bool system, int kind, const char *title, int tn, const char *body, int bn, bool trusted)
{
    struct notify_item it;
    memset(&it, 0, sizeof(it));             /* records are copied to apps whole: no kernel stack bytes behind the texts */
    it.kind = (uint8_t)notify_kind_ok(kind);
    it.system = system;
    notify_copy_text(it.app, sizeof(it.app), app, NOTIFY_APP_MAX);
    notify_copy_text(it.title, sizeof(it.title), title, tn);
    notify_copy_text(it.body, sizeof(it.body), body, bn);
    if (!it.title[0] || !it.app[0]) return NOTIFY_EMPTY;
    if (!trusted && !notify_allowed(it.app)) return NOTIFY_DENIED;
    if (notify_muted(it.app, system)) return NOTIFY_MUTED;
    uint32_t now = millis();
    it.at_s = (uint32_t)(platform_time_us() / 1000000u);
    int r = NOTIFY_LIMITED;
    irq_state_t f = arch_irq_save();
    if (rate_ok(it.app, system, now)) {
        store(&it);
        ordinary_seq = seq;
        r = NOTIFY_OK;
    }
    arch_irq_restore(f);
    if (r == NOTIFY_OK) sound(false);
    return r;
}

/* Name of the calling kernel task (processes: see sys_notify_post in proc/sys_c3.c) */
static const char *caller_name(void)
{
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    return me->name;
}

int notify_post_n(int kind, const char *title, int title_len, const char *body, int body_len)
{
    return post(caller_name(), true, kind, title, title_len, body, body_len, false);
}

int notify_post_kind(int kind, const char *title, const char *body)
{
    return post(caller_name(), true, kind, title, NOTIFY_TITLE_MAX, body, NOTIFY_BODY_MAX, false);
}

int notify_post(const char *title, const char *body) { return notify_post_kind(NOTIFY_INFO, title, body); }

int notify_system_kind(int kind, const char *title, const char *body)
{
    return post("system", true, kind, title, NOTIFY_TITLE_MAX, body, NOTIFY_BODY_MAX, true);
}

int notify_system(const char *title, const char *body) { return notify_system_kind(NOTIFY_INFO, title, body); }

int notify_post_as(const char *app, bool system, int kind, const char *title, const char *body)
{
    if (!notify_name_ok(app)) return NOTIFY_EMPTY;
    return post(app, system, kind, title, NOTIFY_TITLE_MAX, body, NOTIFY_BODY_MAX, true);
}

int notify_post_ex(const struct notify_req *r, uint32_t *id_out)
{
    struct live_entry e;
    if (id_out) *id_out = 0;
    int res = live_prepare(&e, r);
    if (res != NOTIFY_OK) return res;
    if (notify_muted(e.item.app, e.item.system)) return NOTIFY_MUTED;
    bool sticky = (e.flags & NOTIFY_F_STICKY) != 0, alarm = (e.flags & NOTIFY_F_ALARM) != 0;
    /* an entry without flags under Do Not Disturb only goes to the history; a sticky one waits in the queue */
    bool queue = e.flags != 0 || !setting_get_int(NOTIFY_DND_KEY, 0);
    uint32_t now = millis();
    e.item.at_s = (uint32_t)(platform_time_us() / 1000000u);
    irq_state_t f = arch_irq_save();
    if ((queue && live.n >= NOTIFY_LIVE_MAX) || (!sticky && !rate_ok(e.item.app, e.item.system, now))) {
        res = NOTIFY_FULL;
    } else {
        store(&e.item);
        e.seq = seq;
        if (queue) {
            uint32_t id = live_add(&live, &e);
            if (id_out) *id_out = id;           /* before the display server can see the entry */
        }
    }
    arch_irq_restore(f);
    if (res == NOTIFY_OK && queue) sound(alarm);
    return res;
}

/* Take an entry out of the queue. Whoever gets true owns it: the user's press or a notify_close(). */
static bool take(uint32_t id, struct live_entry *out)
{
    irq_state_t f = arch_irq_save();
    bool mine = live_take(&live, id, out);
    if (mine) changed_now();
    arch_irq_restore(f);
    return mine;
}

bool notify_close(uint32_t id) { return take(id, NULL); }

int notify_alarms(struct notify_alarm *out, int max)
{
    irq_state_t f = arch_irq_save();
    int n = live_alarms(&live, out, max);
    arch_irq_restore(f);
    return n;
}

/* The unread mark stays as it is: whoever answers on the lock screen has not seen the history. */
bool notify_alarm_press(uint32_t id, int button)
{
    struct live_entry e;
    irq_state_t f = arch_irq_save();
    bool mine = live_take_alarm(&live, id, button, &e);
    if (mine) changed_now();
    arch_irq_restore(f);
    if (mine && e.on_action) e.on_action(e.id, button, e.ctx);
    return mine;
}

int notify_count(void) { return (int)count; }

bool notify_get(int index, struct notify_item *out)
{
    bool ok = false;
    irq_state_t f = arch_irq_save();
    if (index >= 0 && (uint32_t)index < count) {
        *out = ring[(seq - 1 - (uint32_t)index) % NOTIFY_HISTORY];
        ok = true;
    }
    arch_irq_restore(f);
    return ok;
}

void notify_clear(void)
{
    irq_state_t f = arch_irq_save();
    count = 0;
    changed_now();
    arch_irq_restore(f);
}

void notify_session_end(void)
{
    irq_state_t f = arch_irq_save();
    count = 0;
    live.n = 0;
    changed_now();
    arch_irq_restore(f);
}

/* ================= overlay (display server task only) ================= */

#define PANEL_ROWS   6          /* notifications visible in the history panel; the wheel scrolls the rest */

/* Every size and color below is a design token of include/uitheme.h (UI_DS_*; docs/ui/design-system.md,
 * section 8 "Notification", "Push button", "Top bar", "Scroll bar"); this file holds no size or color of its
 * own. */

struct notify_rect { int x, y, w, h; };     /* own name: the display server has a different rect */

static struct notify_rect bell;
static bool toast_on, panel_open, dirty;
static uint32_t toast_until, seen_change, seen_seq, seen_ordinary;
static struct notify_item toast;        /* what the toast shows: a copy taken when it opens, so that an entry which
                                           arrives without a toast (Do Not Disturb) never appears in it */
static uint32_t toast_seq;              /* value of seq when the toast opened */
static uint32_t read_seq;               /* value of seq when the user last looked: opened or closed the panel with the
                                           bell, or dismissed a toast. Anything posted later is unread (the red dot). */
static int first;                       /* index of the first row shown in the panel */
static enum { H_NONE, H_BELL, H_GEAR, H_CLEAR, H_THUMB } hot;    /* what the pointer is over */
static int ptr_x = -1, ptr_y = -1;      /* where it was last: the buttons of the cards light up under it */
static uint32_t hot_card_id;            /* the card button under the pointer: its entry, 0 = none */
static int hot_card_btn;

/* The live entries on screen, stacked under the bar. They are copies, so what is painted is what a press
 * answers, whatever happens to the queue meanwhile. */
static struct live_entry shown[NOTIFY_LIVE_VISIBLE];
static int nshown;
static struct card { struct notify_rect box, btn[2]; } cards[NOTIFY_LIVE_VISIBLE];     /* btn[i].w == 0: none */
static int ncards;                      /* cards[i] shows shown[i] */

/* panel layout, computed by layout() */
static struct {
    struct notify_rect box;                    /* toast or panel; w == 0: nothing shown */
    int rows;
    int row_y[PANEL_ROWS + 1];                 /* top of each row (its divider); [rows]: the end of the list */
    struct notify_rect gear_btn, clear_btn, track;    /* w == 0: not shown */
    uint32_t top_seq;                          /* value of seq when the rows were laid out */
} L;

/* Every color comes from the design palettes of include/uitheme.h through this one function. The theme
 * colors follow the system theme (ui.dark); the accents are the same in both themes. */
enum { C_BG, C_TEXT, C_DIM, C_LINE, C_SURFACE, C_HOVER, C_ON_ACCENT, C_ACCENT, C_ACCENT_HOVER, C_DOT, C_KIND /* + enum notify_kind */ };
static bool dark;
#define PAL(n) (dark ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)
static uint32_t col(int role)
{
    switch (role) {
    case C_BG:        return PAL(BAR_BG);               /* toast and panel: the fill of the top bar */
    case C_TEXT:      return PAL(TEXT);
    case C_DIM:       return PAL(DIM);                  /* body line, sender line and time */
    case C_LINE:      return PAL(LINE);                 /* border, dividers, button outline, scroll thumb */
    case C_HOVER:     return PAL(HOVER);                /* bell cell and buttons under the pointer */
    case C_SURFACE:   return PAL(SURFACE);              /* normal push button, scroll track */
    case C_ON_ACCENT: return PAL(ON_ACCENT);
    case C_ACCENT:    return UI_DS_PINK;                /* default button; the bell cell while its panel is open */
    case C_ACCENT_HOVER: return PAL(DEFAULT_HOVER);
    case C_DOT:       return UI_DS_RED;                 /* unread dot */
    case C_KIND + NOTIFY_SUCCESS: return UI_DS_GREEN;
    case C_KIND + NOTIFY_WARNING: return UI_DS_YELLOW;
    case C_KIND + NOTIFY_ERROR:   return UI_DS_RED;
    default:          return UI_DS_TEAL;                /* info */
    }
}

static bool inside(const struct notify_rect *r, int x, int y) { return r->w > 0 && x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h; }

/* An installed app's notification has a third line that names it, in the small face; the system's have none. */
static int sender_h(const struct notify_item *it) { return it->system ? 0 : gfx_font_height(GFX_SMALL); }
/* Height of the title line, the body line and the sender line. */
static int text_h(const struct notify_item *it) { return gfx_font_height(GFX_BOLD) + gfx_font_height(GFX_BODY) + sender_h(it); }

/* Horizontal extent of the content: the text starts after the border, the kind strip and the padding and
 * ends at the padding before the right border. The notification rows also leave room for the scroll bar. */
static int text_x(const struct notify_rect *b)    { return b->x + UI_DS_BORDER + UI_DS_NOTIFY_STRIP + UI_DS_SP4; }
static int box_right(const struct notify_rect *b) { return b->x + b->w - UI_DS_BORDER - UI_DS_SP4; }
static int rows_right(void) { return box_right(&L.box) - L.track.w; }
/* A toast without buttons: border, padding, the text lines, padding, border */
static int toast_h(const struct notify_item *it) { return text_h(it) + 2 * (UI_DS_SP2 + UI_DS_BORDER); }

/* The notification of row `row`, counted from the history as it was laid out: what arrived since has moved
 * the indices of notify_get(), and a click must reach the row that is on screen. */
static bool row_item(int row, struct notify_item *out)
{
    irq_state_t f = arch_irq_save();
    uint32_t index = seq - L.top_seq + (uint32_t)(first + row);
    bool ok = index < count;
    if (ok) *out = ring[(seq - 1 - index) % NOTIFY_HISTORY];
    arch_irq_restore(f);
    return ok;
}

/* The history panel: a header with its two buttons, then one row per notification (or the empty row), then the
 * bottom border. It hangs from the bar, its right edge on the right edge of the bell cell. */
static void layout_panel(void)
{
    int n = (int)count;
    struct notify_item it;
    L.top_seq = seq;
    L.box = (struct notify_rect){ bell.x + bell.w - UI_DS_NOTIFY_PANEL_W, bell.y + bell.h, UI_DS_NOTIFY_PANEL_W, 0 };
    if (L.box.x < 0) L.box.x = 0;
    L.rows = n < PANEL_ROWS ? n : PANEL_ROWS;
    if (first > n - L.rows) first = n - L.rows;
    if (first < 0) first = 0;
    int y = L.box.y + UI_DS_NOTIFY_HEAD_H;
    for (int i = 0; i < L.rows; i++) {
        L.row_y[i] = y;
        y += UI_DS_NOTIFY_ROW_H + (row_item(i, &it) ? sender_h(&it) : 0);
    }
    L.row_y[L.rows] = y;
    int end = L.rows ? y : y + UI_DS_BORDER + UI_DS_ROW_H;
    L.box.h = end + UI_DS_BORDER - L.box.y;
    if (n > L.rows)
        L.track = (struct notify_rect){ L.box.x + L.box.w - UI_DS_BORDER - UI_DS_SCROLL_W, L.row_y[0], UI_DS_SCROLL_W, y - L.row_y[0] };

    int right = box_right(&L.box), by = L.box.y + (UI_DS_NOTIFY_HEAD_H - UI_DS_CTRL_H) / 2;
    if (n) {
        int bw = gfx_text_width(GFX_SMALL, "Clear all") + 2 * (UI_DS_BTN_PAD + UI_DS_BORDER);
        L.clear_btn = (struct notify_rect){ right - bw, by, bw, UI_DS_CTRL_H };
        right -= bw + UI_DS_CTRL_GAP;
    }
    L.gear_btn = (struct notify_rect){ right - UI_DS_ICON_BTN_W, by, UI_DS_ICON_BTN_W, UI_DS_CTRL_H };
}

/* The cards of the live entries from x, y downwards. A card is a toast; with actions, a row of buttons follows
 * the text, right-aligned, the last (default) button at the right. Returns where the next box starts. */
static int layout_cards(int x, int y)
{
    ncards = nshown;
    for (int i = 0; i < nshown; i++) {
        const struct live_entry *e = &shown[i];
        struct card *c = &cards[i];
        c->box = (struct notify_rect){ x, y, UI_DS_NOTIFY_W, toast_h(&e->item) };
        c->btn[0].w = c->btn[1].w = 0;
        if (e->action[0][0]) {
            int by = y + c->box.h - UI_DS_BORDER, right = box_right(&c->box);
            for (int k = 1; k >= 0; k--) {
                if (!e->action[k][0]) continue;
                int bw = gfx_text_width(GFX_SMALL, e->action[k]) + 2 * (UI_DS_BTN_PAD + UI_DS_BORDER);
                c->btn[k] = (struct notify_rect){ right - bw, by, bw, UI_DS_CTRL_H };
                right -= bw + UI_DS_CTRL_GAP;
            }
            c->box.h += UI_DS_CTRL_H + UI_DS_SP2;
        }
        y += c->box.h + UI_DS_NOTIFY_EDGE;
    }
    return y;
}

static int inset;                       /* what a dock on the right edge takes of the screen */
void notify_set_inset(int right) { inset = right; }

/* The stack of live entries hangs under the bar at the right edge, the ordinary toast below it. While the panel
 * is open the stack stands to the left of it. */
static bool full_screen;        /* notify_set_full() */

static void layout(void)
{
    int sw, sh;
    win_screen_size(&sw, &sh);
    int x = sw - inset - UI_DS_NOTIFY_EDGE - UI_DS_NOTIFY_W, y = UI_DS_BAR_H + UI_DS_NOTIFY_EDGE;
    L.gear_btn.w = L.clear_btn.w = L.track.w = 0;
    if (!panel_open && hot != H_BELL) hot = H_NONE;
    if (full_screen) {                  /* the alarms' cards where they stand under the bar, and nothing else */
        L.box.w = 0;
        layout_cards(x, y);
        return;
    }
    if (panel_open) {
        layout_panel();
        x = L.box.x - UI_DS_NOTIFY_EDGE - UI_DS_NOTIFY_W;
        if (x < 0) x = 0;
    }
    y = layout_cards(x, y);
    if (!panel_open) {
        if (toast_on) L.box = (struct notify_rect){ x, y, UI_DS_NOTIFY_W, toast_h(&toast) };
        else L.box.w = 0;
    }
}

static void text_in(struct gfx_surface *s, int font, int x, int y, int maxw, const char *t, uint32_t c)
{
    struct gfx_surface keep = *s;
    gfx_clip(s, x, y, maxw, gfx_font_height(font));
    gfx_text(s, font, x, y, t, c);
    s->cx0 = keep.cx0; s->cy0 = keep.cy0; s->cx1 = keep.cx1; s->cy1 = keep.cy1;
}

/* Push button of the design. Normal: surface fill (hover: the hover color), line outline. Default: accent
 * fill (hover: its hover color), no outline. */
static void button(struct gfx_surface *s, const struct notify_rect *r, bool hovered, bool def)
{
    int fill = def ? (hovered ? C_ACCENT_HOVER : C_ACCENT) : (hovered ? C_HOVER : C_SURFACE);
    gfx_rrect(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, col(fill));
    if (!def) gfx_rrect_border(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, UI_DS_BORDER, col(C_LINE));
}

static void button_label(struct gfx_surface *s, const struct notify_rect *r, const char *label, uint32_t c)
{
    gfx_text(s, GFX_SMALL, r->x + (r->w - gfx_text_width(GFX_SMALL, label)) / 2,
             r->y + (r->h - gfx_font_height(GFX_SMALL)) / 2, label, c);
}

/* The time a notification was posted: "now" for the first minute, then the time of day; the age while the
 * clock is not set. */
static void when_text(char *out, int max, uint32_t at_s)
{
    uint32_t age = (uint32_t)(platform_time_us() / 1000000u) - at_s, tm = time_now();
    if (age < 60) strlcpy(out, "now", (size_t)max);
    else if (tm) {
        struct datetime d;
        time_to_date(time_local(tm - age), &d);
        if (setting_get_int("menubar.clock24", 1)) ksnprintf(out, (size_t)max, "%02u:%02u", d.hour, d.minute);
        else ksnprintf(out, (size_t)max, "%u:%02u %s", d.hour % 12 ? d.hour % 12 : 12, d.minute, d.hour < 12 ? "AM" : "PM");
    } else if (age < 3600) ksnprintf(out, (size_t)max, "%um", (unsigned)(age / 60));
    else ksnprintf(out, (size_t)max, "%uh", (unsigned)(age / 3600));
}

/* One notification in the h pixels below y: the kind strip over the full height; the bold title with the
 * time right-aligned on its line (small face, centred in the line); the body line; for an installed app the
 * line "app:<id>", which is never shortened (the longest id fits). */
static void draw_entry(struct gfx_surface *s, const struct notify_rect *box, int y, int h, int right,
                       const struct notify_item *it)
{
    int hb = gfx_font_height(GFX_BOLD), hs = gfx_font_height(GFX_SMALL), ht = gfx_font_height(GFX_BODY);
    char when[12];
    when_text(when, sizeof(when), it->at_s);
    gfx_fill(s, box->x + UI_DS_BORDER, y, UI_DS_NOTIFY_STRIP, h, col(C_KIND + it->kind));
    int tx = text_x(box), ty = y + (h - text_h(it)) / 2;
    int mw = gfx_text_width(GFX_SMALL, when);
    gfx_text(s, GFX_SMALL, right - mw, ty + (hb - hs) / 2, when, col(C_DIM));
    text_in(s, GFX_BOLD, tx, ty, right - mw - UI_DS_SP4 - tx, it->title, col(C_TEXT));
    text_in(s, GFX_BODY, tx, ty + hb, right - tx, it->body, col(C_DIM));
    if (!it->system) {
        char sender[NOTIFY_SHOWN_MAX];
        notify_shown_name(sender, sizeof(sender), it->app, it->system);
        gfx_text(s, GFX_SMALL, tx, ty + hb + ht, sender, col(C_DIM));
    }
}

/* The bell is a cell of the top bar, like the other icon cells: the hover color under the pointer, filled with
 * the accent while its panel is open; a red dot UI_DS_SP2 inside the top right corner while there are unread
 * notifications. */
static void draw_bell(struct gfx_surface *s)
{
    notify_paint_bell(s, 0, 0);
}

void notify_paint_bell(struct gfx_surface *s, int ox, int oy)
{
    if (bell.w <= 0) return;
    int x = bell.x - ox, y = bell.y - oy;
    if (panel_open || hot == H_BELL) gfx_fill(s, x, y, bell.w, bell.h, col(panel_open ? C_ACCENT : C_HOVER));
    icon12(s, "bell", x + (bell.w - ICON12) / 2, y + (bell.h - ICON12) / 2, col(panel_open ? C_ON_ACCENT : C_TEXT));
    if (!panel_open && count && read_seq != seq)
        gfx_rrect(s, x + bell.w - UI_DS_SP2 - UI_DS_BAR_DOT, y + UI_DS_SP2, UI_DS_BAR_DOT, UI_DS_BAR_DOT, UI_DS_BAR_DOT / 2, col(C_DOT));
}

/* The box of a toast: the fill of the top bar in a square line border */
static void draw_frame(struct gfx_surface *s, const struct notify_rect *b)
{
    gfx_fill(s, b->x, b->y, b->w, b->h, col(C_BG));
    gfx_rrect_border(s, b->x, b->y, b->w, b->h, UI_DS_RADIUS_NONE, UI_DS_BORDER, col(C_LINE));
}

/* A live entry: the toast's content in its upper part, the buttons below it, the kind strip over all of it */
static void draw_card(struct gfx_surface *s, const struct card *c, const struct live_entry *e)
{
    int y = c->box.y + UI_DS_BORDER, h = toast_h(&e->item) - 2 * UI_DS_BORDER;
    draw_frame(s, &c->box);
    draw_entry(s, &c->box, y, h, box_right(&c->box), &e->item);
    gfx_fill(s, c->box.x + UI_DS_BORDER, y + h, UI_DS_NOTIFY_STRIP, c->box.h - 2 * UI_DS_BORDER - h, col(C_KIND + e->item.kind));
    int last = e->action[1][0] ? 1 : 0;                 /* the last button present is the default one */
    for (int i = 0; i < 2; i++) {
        if (!c->btn[i].w) continue;
        button(s, &c->btn[i], inside(&c->btn[i], ptr_x, ptr_y), i == last);
        button_label(s, &c->btn[i], e->action[i], col(i == last ? C_ON_ACCENT : C_TEXT));
    }
}

static void draw_box(struct gfx_surface *s)
{
    struct notify_item it;
    if (L.box.w <= 0) return;
    int x = L.box.x, y = L.box.y, w = L.box.w, h = L.box.h;
    int in_x = x + UI_DS_BORDER, in_w = w - 2 * UI_DS_BORDER;       /* inside the border */
    if (!panel_open) {
        draw_frame(s, &L.box);
        draw_entry(s, &L.box, y + UI_DS_BORDER, h - 2 * UI_DS_BORDER, box_right(&L.box), &toast);
        return;
    }
    gfx_fill(s, x, y, w, h, col(C_BG));
    gfx_fill(s, x, y, UI_DS_BORDER, h, col(C_LINE));                /* no top border: the panel hangs from the bar */
    gfx_fill(s, x + w - UI_DS_BORDER, y, UI_DS_BORDER, h, col(C_LINE));
    gfx_fill(s, x, y + h - UI_DS_BORDER, w, UI_DS_BORDER, col(C_LINE));

    gfx_text(s, GFX_BODY, in_x + UI_DS_SP4, y + (UI_DS_NOTIFY_HEAD_H - gfx_font_height(GFX_BODY)) / 2, "Notifications", col(C_TEXT));
    button(s, &L.gear_btn, hot == H_GEAR, false);
    icon10(s, "gear", L.gear_btn.x + (L.gear_btn.w - ICON10) / 2, L.gear_btn.y + (L.gear_btn.h - ICON10) / 2, col(C_TEXT));
    if (L.clear_btn.w) {
        button(s, &L.clear_btn, hot == H_CLEAR, false);
        button_label(s, &L.clear_btn, "Clear all", col(C_TEXT));
    }
    if (!L.rows) {                                      /* empty state: a divider and one dim body line, centred */
        static const char empty[] = "No notifications";
        int ey = y + UI_DS_NOTIFY_HEAD_H;
        gfx_fill(s, in_x, ey, in_w, UI_DS_BORDER, col(C_LINE));
        gfx_text(s, GFX_BODY, in_x + (in_w - gfx_text_width(GFX_BODY, empty)) / 2,
                 ey + UI_DS_BORDER + (UI_DS_ROW_H - gfx_font_height(GFX_BODY)) / 2, empty, col(C_DIM));
    }
    for (int i = 0; i < L.rows; i++) {
        int ry = L.row_y[i];
        gfx_fill(s, in_x, ry, in_w, UI_DS_BORDER, col(C_LINE));
        if (row_item(i, &it)) draw_entry(s, &L.box, ry + UI_DS_BORDER, L.row_y[i + 1] - ry - UI_DS_BORDER, rows_right(), &it);
    }
    int n = (int)count;                                 /* it may have been cleared since the panel was laid out */
    if (L.track.w && n > L.rows) {                      /* scroll bar of the design: surface track, thumb with round ends */
        int th = L.track.h * L.rows / n;        /* 32 entries at most: th never gets small */
        gfx_fill(s, L.track.x, L.track.y, L.track.w, L.track.h, col(C_SURFACE));
        gfx_rrect(s, L.track.x + (UI_DS_SCROLL_W - UI_DS_SCROLL_THUMB) / 2, L.track.y + (L.track.h - th) * first / (n - L.rows),
                  UI_DS_SCROLL_THUMB, th, UI_DS_SCROLL_THUMB / 2, col(hot == H_THUMB ? C_DIM : C_LINE));
    }
}

static void draw_all(struct gfx_surface *s)
{
    dark = setting_get_int("ui.dark", 0) != 0;
    if (!full_screen) {
        draw_bell(s);
        draw_box(s);
    }
    for (int i = 0; i < ncards; i++) draw_card(s, &cards[i], &shown[i]);
}

void notify_set_full(bool on)
{
    if (full_screen == on) return;
    full_screen = on;
    if (on) panel_open = false;
    dirty = true;
}

void notify_set_bell(int x, int y, int w, int h) { bell = (struct notify_rect){ x, y, w, h }; }

/* Bring shown[] up to date with the queue. True if the cards must be painted again. Live entries are on screen
 * only while a user is signed in, the screen is not locked and no prompt of the system dims it (the overlay is
 * not painted then, and a card that cannot be seen must not be answerable); until then they stay queued. */
static bool live_tick(uint32_t now_ms, bool changed)
{
    static bool active, dnd, alarms_only;
    static uint32_t settings_seen, minute;
    if (!live.n && !nshown) return false;
    uint32_t sv = settings_version();
    if (sv != settings_seen) { settings_seen = sv; dnd = setting_get_int(NOTIFY_DND_KEY, 0) != 0; changed = true; }
    if ((session_state() == SESSION_ACTIVE && !gui_trusted_prompt_showing()) != active) { active = !active; changed = true; }
    if (now_ms / 60000 != minute) { minute = now_ms / 60000; changed = true; }      /* the time on the cards */
    if (alarms_only != full_screen) { alarms_only = full_screen; changed = true; }
    irq_state_t f = arch_irq_save();
    if (live_expire(&live, now_ms, dnd)) changed = true;
    if (changed) nshown = active ? live_show(&live, now_ms, dnd || alarms_only, shown) : 0;
    arch_irq_restore(f);
    if (!nshown) ncards = 0;            /* at once: nothing lays the overlay out while it is not painted */
    return changed;
}

/* Copy the entry of an ordinary post made since the last call to *out: the newest of them. */
static bool new_ordinary(struct notify_item *out)
{
    irq_state_t f = arch_irq_save();
    uint32_t at = ordinary_seq;
    bool fresh = at != seen_ordinary && seq - at < count;       /* still in the history */
    if (fresh) *out = ring[(at - 1) % NOTIFY_HISTORY];
    seen_ordinary = at;
    arch_irq_restore(f);
    return fresh;
}

bool notify_tick(uint32_t now_ms)
{
    uint32_t c = change;
    bool changed = c != seen_change;
    if (changed) {
        struct notify_item it;
        seen_change = c;
        if (seq != seen_seq) {                          /* something new was posted */
            seen_seq = seq;
            if (panel_open) read_seq = seq;
        }
        if (new_ordinary(&it) && !panel_open && !setting_get_int(NOTIFY_DND_KEY, 0)) {
            toast = it;
            toast_on = true;
            toast_seq = seen_ordinary;
            toast_until = now_ms + NOTIFY_TOAST_MS;
        }
        if (!count) toast_on = false;
        dirty = true;
    }
    if (toast_on && (int32_t)(now_ms - toast_until) >= 0) { toast_on = false; dirty = true; }
    if (live_tick(now_ms, changed)) dirty = true;
    bool d = dirty;
    dirty = false;
    return d;
}

/* In how many ms notify_tick() has something to do by itself: a toast or a card ends. UINT32_MAX: nothing. */
uint32_t notify_next_ms(uint32_t now_ms)
{
    uint32_t ms = UINT32_MAX;
    if (toast_on) ms = (int32_t)(toast_until - now_ms) > 0 ? toast_until - now_ms : 1;
    irq_state_t f = arch_irq_save();
    for (int i = 0; i < live.n; i++) {
        const struct live_entry *e = &live.e[i];
        if ((e->flags & NOTIFY_F_STICKY) || !e->seen) continue;
        uint32_t left = (int32_t)(e->until_ms - now_ms) > 0 ? e->until_ms - now_ms : 1;
        if (left < ms) ms = left;
    }
    arch_irq_restore(f);
    return ms;
}

int notify_layout(struct display_rect out[NOTIFY_OVERLAY_RECTS])
{
    layout();
    int n = 0;
    if (bell.w > 0 && !full_screen) out[n++] = (struct display_rect){ bell.x, bell.y, bell.x + bell.w, bell.y + bell.h };
    if (L.box.w > 0) out[n++] = (struct display_rect){ L.box.x, L.box.y, L.box.x + L.box.w, L.box.y + L.box.h };
    if (ncards) {                               /* one rectangle around the stack; the gaps in it are not painted */
        const struct notify_rect *top = &cards[0].box, *end = &cards[ncards - 1].box;
        out[n++] = (struct display_rect){ top->x, top->y, top->x + top->w, end->y + end->h };
    }
    return n;
}

void notify_draw(struct gfx_surface *s) { draw_all(s); }

/* The card at x, y, or -1 */
static int card_at(int x, int y)
{
    for (int i = 0; i < ncards; i++)
        if (inside(&cards[i].box, x, y)) return i;
    return -1;
}

/* Start the app of a notification, or bring the running one forward (win_launch(), "One instance" in
 * docs/apps/apps.md). A system program is a command of its name. An installed app is named by the path of its
 * program, so that its id can never select a shell command or a program of the system. */
static void open_app(const struct live_entry *e)
{
    char line[sizeof("/data/apps//app.elf ") + NOTIFY_APP_MAX + NOTIFY_ARGS_MAX];
    if (e->item.system) ksnprintf(line, sizeof(line), "%s %s", e->item.app, e->open_args);
    else ksnprintf(line, sizeof(line), "/data/apps/%s/app.elf %s", e->item.app, e->open_args);
    win_launch(line);
}

/* A click on a row of the history opens the app of its sender. The history keeps no arguments and no answer:
 * a row never runs on_action, also while the entry is still live. A system poster that is not a program (the
 * kernel, a service, a command) has nothing to open, and the panel stays. */
static void row_press(int x, int y)
{
    if (x < L.box.x || (L.track.w && x >= L.track.x)) return;
    for (int i = 0; i < L.rows; i++) {
        if (y < L.row_y[i] || y >= L.row_y[i + 1]) continue;
        struct live_entry e = { 0 };
        if (!row_item(i, &e.item) || (e.item.system && !session_system_app(e.item.app))) return;
        panel_open = false;
        open_app(&e);
        return;
    }
}

/* A press on a card is an answer if it is made with the main button: on one of its buttons, or anywhere above
 * the button row to open the app. */
static void card_press(int i, int x, int y, int button)
{
    const struct card *c = &cards[i];
    struct live_entry e;
    int action = NOTIFY_ACT_OPEN;
    if (button != 1) return;
    if (c->btn[0].w && y >= c->btn[0].y) {
        if (inside(&c->btn[0], x, y)) action = 0;
        else if (inside(&c->btn[1], x, y)) action = 1;
        else return;                                    /* just missed a button: not an answer */
    }
    if (!take(shown[i].id, &e)) return;                 /* closed by its owner a moment ago */
    if (e.seq > read_seq) read_seq = e.seq;
    if (e.on_action) e.on_action(e.id, action, e.ctx);
    if (action == NOTIFY_ACT_OPEN && e.open_args[0]) open_app(&e);
}

bool notify_press(int x, int y, int button)
{
    if (full_screen) {                  /* a card takes the click; only its buttons do something */
        int c = card_at(x, y);
        if (c < 0) return false;
        if (cards[c].btn[0].w && y >= cards[c].btn[0].y) card_press(c, x, y, button);
        dirty = true;
        return true;
    }
    if (inside(&bell, x, y)) {
        if (button != 1) return true;
        panel_open = !panel_open;
        toast_on = false;
        read_seq = seq;
        first = 0;
        dirty = true;
        return true;
    }
    int c = card_at(x, y);
    if (c >= 0) { card_press(c, x, y, button); return true; }
    if (!inside(&L.box, x, y)) {
        if (!panel_open) return false;
        panel_open = false;                             /* a click elsewhere closes the panel and is used up, like a menu */
        dirty = true;
        return y >= UI_DS_BAR_H;                          /* ...except on the top bar: one click switches to another bar popup */
    }
    dirty = true;
    if (!panel_open) {                          /* click on the toast: dismiss; what arrived without one stays unread */
        toast_on = false;
        read_seq = toast_seq;
        return true;
    }
    if (button != 1) return true;
    if (inside(&L.clear_btn, x, y)) notify_clear();
    else if (inside(&L.gear_btn, x, y)) {
        panel_open = false;
        win_launch("prefs notifications");              /* muting an app is done there */
    } else row_press(x, y);
    return true;
}

bool notify_covers(int x, int y) { return (!full_screen && inside(&L.box, x, y)) || card_at(x, y) >= 0; }

bool notify_hover(int x, int y)
{
    int now = H_NONE, btn = 0;
    uint32_t id = 0;
    ptr_x = x;
    ptr_y = y;
    for (int i = 0; i < ncards; i++)
        for (int k = 0; k < 2; k++)
            if (inside(&cards[i].btn[k], x, y)) { id = shown[i].id; btn = k; }
    bool moved = id != hot_card_id || (id && btn != hot_card_btn);
    hot_card_id = id;
    hot_card_btn = btn;
    if (inside(&bell, x, y)) now = H_BELL;
    else if (panel_open) {                              /* the buttons and the track have w == 0 when not shown */
        if (inside(&L.gear_btn, x, y)) now = H_GEAR;
        else if (inside(&L.clear_btn, x, y)) now = H_CLEAR;
        else if (inside(&L.track, x, y)) now = H_THUMB;
    }
    if (now == (int)hot) return moved;
    hot = now;
    return true;
}

bool notify_scroll(int x, int y, int lines)
{
    if (!panel_open || !inside(&L.box, x, y)) return false;
    first -= lines;                                     /* layout() clamps it */
    if (first < 0) first = 0;
    dirty = true;
    return true;
}

/* ================= shell ================= */

/* A poster as notify_shown_name() writes it: "files" is the system's, "app:files" an installed app */
static const char *typed_name(const char *arg, bool *system)
{
    size_t n = sizeof(NOTIFY_APP_PREFIX) - 1;
    *system = strncmp(arg, NOTIFY_APP_PREFIX, n) != 0;
    return *system ? arg : arg + n;
}

APP(notify, "send [-k kind] <title> [body] | as <app> [-k kind] <title> [body] | list | clear | mute <app> |\n"
            "               unmute <app> (an installed app is written app:<id>)", "desktop notifications")
{
    bool system = true;
    static const char *const why[] = { "sent", "no title", "not allowed", "muted", "rate limited" };     /* of the plain posts */
    if (argc >= 3 && (!strcmp(argv[1], "send") || !strcmp(argv[1], "as"))) {
        bool as = argv[1][0] == 'a';
        int a = as ? 3 : 2, kind = NOTIFY_INFO;                 /* a: index of the title */
        if (argc > a + 1 && !strcmp(argv[a], "-k")) {
            for (kind = 0; kind < NOTIFY_KINDS && strcmp(argv[a + 1], kind_names[kind]); kind++) ;
            if (kind == NOTIFY_KINDS) { printf("notify: kind is info, success, warning or error\n"); return 1; }
            a += 2;
        }
        if (argc <= a) return USAGE;
        const char *body = argc > a + 1 ? argv[a + 1] : "";
        const char *app = as ? typed_name(argv[2], &system) : NULL;
        int r = as ? notify_post_as(app, system, kind, argv[a], body) : notify_post_kind(kind, argv[a], body);
        printf("notify: %s\n", why[-r]);
        return r ? 1 : 0;
    }
    if (argc == 2 && !strcmp(argv[1], "list")) {
        struct notify_item it;
        char name[NOTIFY_SHOWN_MAX];
        for (int i = 0; notify_get(i, &it); i++) {
            notify_shown_name(name, sizeof(name), it.app, it.system);
            printf("%-12s %-8s %s%s%s\n", name, notify_kind_name(it.kind), it.title, it.body[0] ? ": " : "", it.body);
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "clear")) { notify_clear(); return 0; }
    if (argc == 3 && (!strcmp(argv[1], "mute") || !strcmp(argv[1], "unmute"))) {
        const char *app = typed_name(argv[2], &system);
        if (notify_set_muted(app, system, argv[1][0] == 'm') < 0) { printf("notify: cannot change %s\n", argv[2]); return 1; }
        return 0;
    }
    return USAGE;
}
