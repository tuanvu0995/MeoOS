/* Ending the session or the system: ask the apps first (docs/ui/lifecycle.md).
 *
 * From the screen (menu, shortcut, System Settings) the request is a state of the display server, never a wait inside it:
 * every window gets WIN_EV_CLOSE with the reason, and the desktop stays usable. When all windows are gone the
 * action happens. If some are left after PANEL_AFTER_MS, a panel lists their apps with "Cancel" and
 * "... anyway"; nothing happens on its own after that. The panel is drawn by the display server above every
 * window, and injected input cannot press it.
 *
 * Forced paths (a console command, a program, the updater) do not come here for an answer: system_shutdown()
 * calls win_end_all(), which asks and waits a bounded time. */
#include "c3os.h"
#include "appicon.h"
#include "ending.h"
#include "gui_session.h"
#include "session.h"
#include "uitheme.h"
#include <string.h>

#define PANEL_AFTER_MS 1500     /* windows that are not gone by then are listed */
#define ARM_MS         500      /* a press this soon after the panel appears was meant for what was there before */
#define FORCED_WAIT_MS 5000     /* a forced shutdown waits this long for the windows */
#define LOCK_WAIT_MS   1000     /* and this long for a display server that does not answer */
#define POLL_WAIT_MS   50
#define ROWS           4        /* apps named in the panel; more are counted */

/* A window of the design system, the size of the administrator dialog (docs/ui/design-system.md) */
#define PANEL_W        360
#define EDGE           8        /* from the frame to text, icons and buttons, inside the frame at the sides */
#define SIDE           (UI_DS_BORDER + EDGE)
#define HEAD_DOWN      2        /* the counting line sits this much below the middle of its room */
#define HEAD_H         32       /* the line that counts the apps */
#define LIST_PAD       4        /* above the first and below the last row */
#define ROW_H          24       /* an app without a text of its own */
#define ROW_TEXT_H     42       /* with one */
#define MORE_H         24
#define FOOT_H         36
#define ICON           16
#define BOTTOM         16       /* from the panel to the bottom of the screen */

__attribute__((weak)) int session_logout(void);     /* gui/session.c, as compositor.c declares it */

struct box { int x, y, w, h; };

static struct {
    int reason;                         /* WIN_CLOSE_*; WIN_CLOSE_WINDOW (0): nothing is waiting */
    bool shown;
    bool aside;                         /* a file chooser is open: the panel would cover its buttons */
    uint32_t since;                     /* ms */
    uint32_t shown_at;
    int napps;                          /* all of them; only the first ROWS are kept */
    struct end_app app[ROWS];
    struct box box, close, cancel, anyway, row[ROWS];
    int hot;                            /* the button or row under the pointer: HOT_* */
    bool pressed;                       /* the press was on the panel: its release is ours too */
} req;

enum { HOT_NONE, HOT_CANCEL, HOT_ANYWAY, HOT_ROW };

static uint32_t now_ms(void) { return (uint32_t)(platform_time_us() / 1000); }
static bool in(const struct box *b, int x, int y) { return x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h; }
static bool visible(void) { return req.reason && req.shown && !req.aside; }
static void damage_box(void) { gui_damage(req.box.x, req.box.y, req.box.w, req.box.h); }

static const char *title(void)
{
    return req.reason == WIN_CLOSE_SIGN_OUT ? "Log out" : req.reason == WIN_CLOSE_RESTART ? "Restart" : "Shut down";
}
static const char *anyway_label(void)
{
    return req.reason == WIN_CLOSE_SIGN_OUT ? "Log out anyway"
         : req.reason == WIN_CLOSE_RESTART ? "Restart anyway" : "Shut down anyway";
}
static int action(void)
{
    return req.reason == WIN_CLOSE_SIGN_OUT ? INPUT_ACT_LOGOUT
         : req.reason == WIN_CLOSE_RESTART ? INPUT_ACT_RESTART : INPUT_ACT_SHUTDOWN;
}

static int button_w(const char *label) { return gfx_text_width(GFX_SMALL, label) + 2 * (UI_DS_BTN_PAD + UI_DS_BORDER); }

/* Centred at the bottom of the screen, away from the dialogs apps centre in their windows. The height follows
 * the content. */
static void layout(void)
{
    int sw, sh, rows = req.napps < ROWS ? req.napps : ROWS, list = 0;
    win_screen_size(&sw, &sh);
    for (int i = 0; i < rows; i++) list += req.app[i].hold[0] ? ROW_TEXT_H : ROW_H;
    if (req.napps > ROWS) list += MORE_H;
    int h = UI_TITLE_H + HEAD_H + 2 * (UI_DS_BORDER + LIST_PAD) + list + FOOT_H;
    req.box = (struct box){ (sw - PANEL_W) / 2, sh - h - BOTTOM, PANEL_W, h };
    req.close = (struct box){ req.box.x + UI_TB_X, req.box.y + (UI_TITLE_H - UI_TB_DOT) / 2, UI_TB_DOT, UI_TB_DOT };
    int y = req.box.y + UI_TITLE_H + HEAD_H + UI_DS_BORDER + LIST_PAD;
    for (int i = 0; i < ROWS; i++) {
        int rh = i < rows ? (req.app[i].hold[0] ? ROW_TEXT_H : ROW_H) : 0;
        req.row[i] = (struct box){ req.box.x + UI_DS_BORDER, y, rh ? PANEL_W - 2 * UI_DS_BORDER : 0, rh };
        y += rh;
    }
    int by = req.box.y + h - EDGE - UI_DS_CTRL_H, right = req.box.x + PANEL_W - SIDE;
    int aw = button_w(anyway_label()), cw = button_w("Cancel");
    req.anyway = (struct box){ right - aw, by, aw, UI_DS_CTRL_H };
    req.cancel = (struct box){ right - aw - UI_DS_CTRL_GAP - cw, by, cw, UI_DS_CTRL_H };
}

static int hot_at(int x, int y)
{
    if (in(&req.cancel, x, y) || in(&req.close, x, y)) return HOT_CANCEL;
    if (in(&req.anyway, x, y)) return HOT_ANYWAY;
    for (int i = 0; i < ROWS; i++) if (in(&req.row[i], x, y)) return HOT_ROW + i;
    return HOT_NONE;
}

/* Stop waiting. The session goes on as it was. */
static void drop(void)
{
    if (!req.reason) return;
    if (req.shown) damage_box();
    req.reason = WIN_CLOSE_WINDOW;
    req.shown = req.pressed = false;
    gui_end_forget();
}

static void commit(void)
{
    int reason = req.reason;
    if (req.shown) damage_box();
    req.reason = WIN_CLOSE_WINDOW;
    req.shown = req.pressed = false;
    gui_end_forget();
    if (reason != WIN_CLOSE_SIGN_OUT) system_shutdown_unless_started(reason == WIN_CLOSE_RESTART);
    else if (!system_shutting_down() && session_logout) session_logout();
}

/* Ask the windows and wait: ending_tick() carries it on */
static void begin(int reason)
{
    if (req.reason == reason || system_shutting_down()) return;
    if (req.reason) {                   /* another choice while one is waiting: it takes the other's place */
        gui_end_forget();
        req.napps = 0;                  /* the panel is laid out anew, and arms anew: its label changed */
        req.shown_at = now_ms();
    } else {
        req.shown = false;
        req.since = now_ms();
    }
    req.reason = reason;
    gui_end_ask(reason, -1);
}

void ending_request(int reason)
{
    begin(reason);
    if (req.reason && !gui_end_apps(NULL, 0, -1)) commit();
}

/* For a program that asks on behalf of the person (kernel/power.c); without the lock. The action is never
 * carried out here but by the next ending_tick(), in the display server. The lock is waited for without a limit:
 * a person asked for this, and nothing may be forced on them because the display server is slow. */
bool win_end_request(int reason)
{
    if (!win_available() || session_state() != SESSION_ACTIVE) return false;
    gui_lock();
    begin(reason);
    gui_unlock();
    return true;
}

bool ending_pending(void) { return req.reason != 0; }

void ending_tick(void)
{
    if (!req.reason) return;
    if (session_state() != SESSION_ACTIVE) { drop(); return; }      /* locked meanwhile: stay signed in */
    gui_end_ask_new(req.reason);                /* an app started meanwhile is asked too */
    static struct end_app now[ROWS];
    memset(now, 0, sizeof(now));
    int n = gui_end_apps(now, ROWS, -1);
    if (!n) { commit(); return; }
    bool aside = gui_end_choosing();
    if (aside != req.aside) {
        req.aside = aside;
        if (!aside) req.shown_at = now_ms();    /* back again: it arms anew */
        if (req.shown) damage_box();
    }
    bool changed = n != req.napps || memcmp(now, req.app, sizeof(now));
    req.napps = n;
    memcpy(req.app, now, sizeof(now));
    if (!req.shown) {
        if (now_ms() - req.since < PANEL_AFTER_MS) return;
        req.shown = true;
        req.shown_at = now_ms();
        changed = true;
    }
    if (changed) { damage_box(); layout(); damage_box(); }
}

/* One line of text in w pixels; what does not fit ends in "..." */
static void line(struct gfx_surface *s, int font, int x, int y, int w, const char *text, uint32_t color)
{
    if (gfx_text_width(font, text) <= w) { gfx_text(s, font, x, y, text, color); return; }
    int n = (int)strlen(text), dots = gfx_text_width(font, "...");
    do {
        do n--; while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80);    /* a whole character */
    } while (n > 0 && gfx_text_width_n(font, text, n) + dots > w);
    gfx_text_n(s, font, x, y, text, n, color);
    gfx_text(s, font, x + gfx_text_width_n(font, text, n), y, "...", color);
}

static void button(struct gfx_surface *s, const struct box *b, const char *label, uint32_t fill, uint32_t line_color,
                   uint32_t text)
{
    gfx_rrect(s, b->x, b->y, b->w, b->h, UI_DS_RADIUS, fill);
    gfx_rrect_border(s, b->x, b->y, b->w, b->h, UI_DS_RADIUS, UI_DS_BORDER, line_color);
    gfx_text(s, GFX_SMALL, b->x + UI_DS_BORDER + UI_DS_BTN_PAD, b->y + (b->h - gfx_font_height(GFX_SMALL)) / 2, label, text);
}

void ending_draw(struct gfx_surface *s, bool dark, int mx, int my)
{
#define DS(n) (dark ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)
    if (!visible()) return;
    const struct box *b = &req.box;
    int hot = hot_at(mx, my), x = b->x + SIDE;
    int small = gfx_font_height(GFX_SMALL), body = gfx_font_height(GFX_BODY), bold = gfx_font_height(GFX_BOLD);
    /* the frame and title bar of a window, as the administrator dialog draws them */
    gfx_rrect(s, b->x, b->y, b->w, b->h, UI_DS_RADIUS, DS(SURFACE));
    gfx_fill(s, b->x, b->y + UI_TITLE_H - 1, b->w, 1, DS(LINE));
    gfx_rrect(s, b->x, b->y + UI_TITLE_H, b->w, b->h - UI_TITLE_H, UI_DS_RADIUS, DS(BG));
    gfx_fill(s, b->x, b->y + UI_TITLE_H, b->w, UI_DS_RADIUS, DS(BG));
    const uint32_t dots[3] = { UI_DS_RED, UI_DS_YELLOW, DS(LINE) };    /* grey: it cannot be maximized */
    for (int i = 0; i < 3; i++)
        gfx_rrect(s, req.close.x + i * UI_TB_STEP, req.close.y, UI_TB_DOT, UI_TB_DOT, UI_TB_DOT / 2, dots[i]);
    gfx_text(s, GFX_SMALL, b->x + (b->w - gfx_text_width(GFX_SMALL, title())) / 2, b->y + (UI_TITLE_H - small) / 2,
             title(), DS(TEXT));

    char text[32];
    if (req.napps == 1) strlcpy(text, "1 app is still open", sizeof(text));
    else ksnprintf(text, sizeof(text), "%d apps are still open", req.napps);
    int y = b->y + UI_TITLE_H;
    gfx_text(s, GFX_BOLD, x, y + (HEAD_H - bold) / 2 + HEAD_DOWN, text, DS(TEXT));
    y += HEAD_H;
    gfx_fill(s, b->x, y, b->w, UI_DS_BORDER, DS(LINE));

    int rows = req.napps < ROWS ? req.napps : ROWS, tx = x + ICON + EDGE, tw = b->x + b->w - SIDE - tx;
    for (int i = 0; i < rows; i++) {
        const struct box *r = &req.row[i];
        const struct end_app *a = &req.app[i];
        if (hot == HOT_ROW + i) gfx_fill(s, r->x, r->y, r->w, r->h, DS(HOVER));
        int ny = r->y + (a->hold[0] ? 2 : (ROW_H - body) / 2);
        appicon_draw(s, x, ny + (body - ICON) / 2, ICON, a->icon, APPICON_BYTES, a->app, a->name);
        line(s, GFX_BODY, tx, ny, tw, a->name, DS(TEXT));
        if (a->hold[0]) line(s, GFX_SMALL, tx, ny + body, tw, a->hold, DS(DIM));
    }
    y = req.row[rows - 1].y + req.row[rows - 1].h;
    if (req.napps > ROWS) {
        ksnprintf(text, sizeof(text), "and %d more", req.napps - ROWS);
        gfx_text(s, GFX_SMALL, x, y + (MORE_H - small) / 2, text, DS(DIM));
        y += MORE_H;
    }
    gfx_fill(s, b->x, y + LIST_PAD, b->w, UI_DS_BORDER, DS(LINE));

    button(s, &req.cancel, "Cancel", hot == HOT_CANCEL && !in(&req.close, mx, my) ? DS(HOVER) : DS(SURFACE), DS(LINE),
           DS(TEXT));
    uint32_t red = hot == HOT_ANYWAY ? DS(DANGER_HOVER) : DS(DANGER);
    button(s, &req.anyway, anyway_label(), red, red, DS(ON_DANGER));
    gfx_rrect_border(s, b->x, b->y, b->w, b->h, UI_DS_RADIUS, UI_DS_BORDER, gui_accent_line());
#undef DS
}

bool ending_overlaps(int x, int y, int w, int h)
{
    const struct box *b = &req.box;
    return visible() && x < b->x + b->w && x + w > b->x && y < b->y + b->h && y + h > b->y;
}

bool ending_button(int button_bit, bool down, int x, int y)
{
    if (!down) {
        if (!req.pressed) return false;
        req.pressed = false;
        return true;
    }
    if (!visible() || !in(&req.box, x, y)) return false;
    req.pressed = true;
    int hot = hot_at(x, y);
    if (button_bit != 1 || hot == HOT_NONE || now_ms() - req.shown_at < ARM_MS || !input_may(action())) return true;
    if (hot == HOT_CANCEL) drop();
    else if (hot == HOT_ANYWAY) commit();
    else gui_end_raise(&req.app[hot - HOT_ROW]);
    return true;
}

bool ending_pointer(int x, int y)
{
    if (!visible()) return false;
    int hot = hot_at(x, y);
    if (hot != req.hot) { req.hot = hot; damage_box(); }
    return in(&req.box, x, y);
}

/* ---- forced paths (kernel/power.c); without the lock ---- */
static uint32_t apps_left(int skip)
{
    if (!gui_lock_within(LOCK_WAIT_MS)) return 0;       /* a display server that is stuck is not waited for */
    int n = gui_end_apps(NULL, 0, skip);
    gui_unlock();
    return (uint32_t)n;
}

bool win_end_needed(int skip)
{
    int server;
    uint32_t serial;
    if (!win_server_task(&server, &serial) || server == current_task->id) return false;    /* it asked already */
    return apps_left(skip) > 0;
}

void win_end_all(bool restart, int skip)
{
    if (!gui_lock_within(LOCK_WAIT_MS)) return;
    drop();                             /* a person was being asked: the machine goes down anyway */
    gui_end_ask(restart ? WIN_CLOSE_RESTART : WIN_CLOSE_SHUTDOWN, skip);
    gui_unlock();
    for (uint32_t start = now_ms(); now_ms() - start < FORCED_WAIT_MS && apps_left(skip); ) task_sleep(POLL_WAIT_MS);
}
