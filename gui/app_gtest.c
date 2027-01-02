/* gtest: draws a test window with the C drawing API (checks the display server).
 * The Vietnamese strings are test data on purpose: they check the font's Vietnamese glyphs.
 * "gtest api" calls the window API without a window instead (tools/gui-headless-test.py).
 * "gtest win TITLE W H" opens an empty window of a given client size, to compare the window frame with the
 * design (docs/ui/design-migration.md, Matching the design).
 * "gtest full" opens a window that enters and leaves full screen as keys say, and prints what the calls answered
 * (tools/fullscreen-test.py).
 * "gtest menu" opens such a window with the menu of the design's context menu board, to compare the menu look.
 * "gtest font" shows the characters a terminal needs beyond Latin text, in the body and the bold face: the
 * prompt symbols, and the box drawing characters and block elements cell against cell, so a gap would show.
 * "gtest icons" shows every built-in app icon in its three sizes, a letter tile, every 12 px line icon with
 * its name and the file icons in their three sizes on tiles, for the same purpose.
 * Built with -DINPUT_INJECT_TEST it also has "gtest inj ...", the device under test of tools/inject-test.py
 * (injected input, trusted windows, screenshots); a normal build has none of that. */
#include "c3os.h"
#include "win.h"
#include "sandbox.h"
#include "session.h"
#include "settings.h"
#include "uitheme.h"
#include "icons.h"
#include "appicon.h"
#include "notify.h"
#include "c3os_syscall.h"
#include "guiperf.h"
#include "gui_session.h"
#include <string.h>

/* ---- gtest api: every call of win.h that takes a window id, with an id that is not a window, and the
 * clipboard calls from a task that owns no window. Each must return its "no such window" / "not focused"
 * value at once, with or without a display. The name is printed before the call, so a call that never
 * returns is the last line on the console. ---- */
#define NO_WIN (-1)

static bool api_surface(void)   { struct gfx_surface s; return win_surface(NO_WIN, &s) == -1; }
static bool api_present(void)   { win_present(NO_WIN); win_present_rect(NO_WIN, 0, 0, 8, 8); return true; }
static bool api_title(void)     { win_set_title(NO_WIN, "none"); return true; }
static bool api_menus(void)     { win_set_menus(NO_WIN, "@none\nFile\n\tQuit"); return true; }
static bool api_resizable(void) { win_set_resizable(NO_WIN); return true; }
static bool api_text(void)      { win_text_input(NO_WIN, WIN_TEXT_NORMAL); return true; }
static bool api_close(void)     { win_close(NO_WIN); return true; }
static bool api_clip_get(void)  { char b[16]; return win_clip_get(b, (int)sizeof(b)) == -1; }
static bool api_clip_size(void) { return win_clip_size() == -1; }
static bool api_clip_set(void)  { return win_clip_set("x", 1) == -1; }

static bool api_wait(void)
{
    struct win_event ev;
    return win_wait(NO_WIN, &ev, 0) == -1 && win_wait(NO_WIN, &ev, 20) == -1;
}

static bool api_screen(void)
{
    int w = 0, h = 0;
    win_screen_size(&w, &h);
    return w > 0 && h > 0;
}

static bool api_create(void)
{
    int id = win_create("gtest api", 120, 80);
    if (!win_available()) return id == -1;
    if (id < 0) return false;
    win_close(id);
    return true;
}

static bool api_begin_move(void) { return win_begin_move(NO_WIN) == -1; }
static bool api_get_rect(void)   { struct win_rect r; return win_get_rect(NO_WIN, &r) == -1; }
static bool api_resize(void)     { return win_resize(NO_WIN, 200, 100) == -1; }

/* win_create_ex: options it must refuse (with or without a display), then windows from good ones */
static bool api_create_ex(void)
{
    union { struct win_opts o; uint8_t raw[WIN_OPTS_MAX + 8]; } u;
    const uint32_t known = sizeof(struct win_opts);
    struct win_rect r;
    memset(&u, 0, sizeof(u));
    u.o.title = "gtest api"; u.o.x = u.o.y = WIN_POS_AUTO; u.o.w = 120; u.o.h = 80;
    if (win_create_ex(NULL) != -1) return false;
    u.o.size = WIN_OPTS_MIN - 1;                            /* too small */
    if (win_create_ex(&u.o) != -1) return false;
    u.o.size = WIN_OPTS_MAX + 1;                            /* too large */
    if (win_create_ex(&u.o) != -1) return false;
    u.o.size = known; u.o.flags = 1u << 31;                 /* a flag nobody knows */
    if (win_create_ex(&u.o) != -1) return false;
    u.o.flags = 0; u.o.size = known + 8; u.raw[known + 7] = 1;      /* an option of a newer version is set */
    if (win_create_ex(&u.o) != -1) return false;
    u.raw[known + 7] = 0;                                   /* a longer struct with nothing set there is fine */
    int id = win_create_ex(&u.o);
    if (!win_available()) return id == -1;
    if (id < 0) return false;
    bool ok = win_get_rect(id, &r) == 0 && r.w == 120 && r.h == 80;
    ok = ok && win_begin_move(id) == -1;                    /* no button is held in this window */
    win_close(id);
    /* tabs in the title bar: never without a title bar; the client area includes the bar */
    u.o.size = known; u.o.flags = WIN_F_TITLE_TABS | WIN_F_FRAMELESS;
    if (win_create_ex(&u.o) != -1) return false;
    u.o.flags = WIN_F_TITLE_TABS;
    id = win_create_ex(&u.o);
    if (id < 0) return false;
    ok = ok && win_get_rect(id, &r) == 0 && r.w == 120 && r.h == 80;
    ok = ok && win_set_tabs_width(id, 40) == 0 && win_set_tabs_width(id, -1) == 0 && win_set_trusted(id) != 0;
    win_close(id);
    ok = ok && win_set_tabs_width(id, 40) == -1;
    u.o.size = known; u.o.flags = WIN_F_FRAMELESS | WIN_F_NO_CHIP | WIN_F_NO_FOCUS;
    u.o.x = -5000; u.o.y = -5000;                           /* a position off the screen is moved onto it */
    id = win_create_ex(&u.o);
    if (id < 0) return false;
    ok = ok && win_get_rect(id, &r) == 0 && r.x == 0 && r.y > 0;
    ok = ok && win_resize(id, 1, 1) == 0 && win_get_rect(id, &r) == 0 && r.w == 80 && r.h == 40;
    ok = ok && win_resize(id, 1 << 30, 1 << 30) == 0 && win_get_rect(id, &r) == 0 && r.x == 0 && r.y > 0;
    win_close(id);
    return ok;
}

/* The window under all others: it takes the whole screen, the rows under the bar too, and keeps it; only one */
static bool api_bottom(void)
{
    struct win_opts o = { .size = sizeof(o), .flags = WIN_F_BOTTOM, .title = "gtest bottom",
                          .x = 100, .y = 100, .w = 120, .h = 80 };      /* place and size are ignored */
    struct win_rect r;
    int id = win_create_ex(&o);
    if (!win_available()) return id == -1;
    if (id < 0) return false;                               /* also when the desktop is running already */
    int sw, sh;
    win_screen_size(&sw, &sh);
    bool ok = win_get_rect(id, &r) == 0 && r.x == 0 && r.y == 0 && r.w == sw && r.h == sh;
    ok = ok && win_create_ex(&o) == -1;
    ok = ok && win_resize(id, 200, 200) == -1 && win_begin_move(id) == -1;
    ok = ok && win_set_trusted(id) != 0;
    /* neither opening it nor closing the window above it gives it the focus */
    int above = win_create("gtest above", 120, 80);
    ok = ok && above >= 0;
    win_close(above);
    struct win_event ev;
    while (win_poll(id, &ev) == 1) ok = ok && !(ev.type == WIN_EV_FOCUS && ev.down);
    win_close(id);
    return ok;
}

/* One app may open as many windows as memory has room for (tools/window-limit-test.py takes it further) */
static bool api_many(void)
{
    int ids[40], n = 0;
    while (n < 40 && (ids[n] = win_create("gtest many", 80, 40)) >= 0) n++;
    for (int i = 0; i < n; i++) win_close(ids[i]);
    return win_available() ? n == 40 : n == 0;
}

/* Did the window get the focus since its queue was last emptied? Empties it. */
static bool got_focus(int id)
{
    struct win_event ev;
    bool got = false;
    while (win_poll(id, &ev) == 1) if (ev.type == WIN_EV_FOCUS && ev.down) got = true;
    return got;
}

/* Another app for win_raise: a task of its own that opens a window and keeps it until told to close it */
static volatile bool raise_quit;
static void raise_other(void *arg)
{
    volatile int *id = arg;
    *id = win_create("gtest raise other", 80, 40);
    while (!raise_quit) task_sleep(10);
    win_close(*id);
}

static int raise_start_other(volatile int *id)
{
    *id = 0;
    int k = task_create("raise-other", raise_other, (void *)id, 4096, current_task->prio, NULL);
    for (int i = 0; k > 0 && i < 100 && !*id; i++) task_sleep(10);
    return *id;
}

static bool is_minimized(int id)
{
    struct gui_win w;
    for (int i = 0; gui_win_info(i, &w); i++) if (w.id == id) return w.minimized;
    return false;
}

/* A click of the left button on the minimize button of the window, which must be the one on top. Injected, so
 * only while the session is active and no trusted window is on screen. */
static void click_minimize(int id)
{
    struct win_rect r;
    if (win_get_rect(id, &r)) return;
    struct win_inject move = { .type = WIN_INJ_POINTER, .x = r.x + UI_TB_X + UI_TB_DOT / 2 + UI_TB_STEP, .y = r.y + UI_TITLE_H / 2 };
    struct win_inject down = { .type = WIN_INJ_BUTTON, .code = 1, .down = 1 }, up = { .type = WIN_INJ_BUTTON, .code = 1 };
    win_inject(&move);
    win_inject(&down);
    win_inject(&up);
    task_sleep(200);
}

static bool raise_check(const char *what, bool ok)
{
    printf("win_raise: %s: %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

/* win_raise: only the caller's own window, only for the app with the focus, never past a trusted window */
static bool api_raise(void)
{
    if (win_raise(NO_WIN) != -1) return false;
    if (!win_available()) return true;
    bool active = session_state() == SESSION_ACTIVE;            /* not before someone has signed in on screen */
    printf("win_raise: session %s\n", active ? "active" : "not active: every raise must be refused");
    bool ok = true;
    volatile int other = 0, other2 = 0;
    raise_quit = false;
    raise_start_other(&other);                                  /* opened first, so ours takes the focus */
    int a = win_create("gtest raise A", 80, 40), b = win_create("gtest raise B", 80, 40);
    if (other <= 0 || a < 0 || b < 0) return raise_check("windows open", false);
    got_focus(a);
    ok &= raise_check("own window, caller has the focus", win_raise(a) == (active ? 0 : WIN_ERR_PERM) && got_focus(a) == active);
    got_focus(other);
    ok &= raise_check("another app's window is refused", win_raise(other) == WIN_ERR_PERM && !got_focus(other));
    if (active) {
        win_raise(b);
        click_minimize(b);
        ok &= raise_check("the minimize button minimized B", is_minimized(b));
        got_focus(b);
        ok &= raise_check("a minimized window is restored and focused", win_raise(b) == 0 && !is_minimized(b) && got_focus(b));
    }
    raise_start_other(&other2);                                 /* another app takes the focus */
    got_focus(a);
    ok &= raise_check("caller without the focus is refused", other2 > 0 && win_raise(a) == WIN_ERR_PERM && !got_focus(a));
    win_close(a);
    win_close(b);
    raise_quit = true;
    task_sleep(100);
    a = win_create("gtest raise A", 80, 40);
    b = win_create("gtest raise B", 80, 40);
    ok &= raise_check("b is marked trusted", a >= 0 && b >= 0 && win_set_trusted(b) == 0);
    got_focus(a);
    ok &= raise_check("refused while a trusted window is up", win_raise(a) == WIN_ERR_PERM && !got_focus(a));
    ok &= raise_check("a trusted window itself is refused", win_raise(b) == WIN_ERR_PERM);
    win_close(a);
    win_close(b);
    return ok;
}

/* win_wait_any. Closes its window a moment later, from another task, while the caller sleeps. */
static void any_closer(void *arg)
{
    task_sleep(200);
    win_close((int)(intptr_t)arg);
}

static void any_drain(int id) { struct win_event ev; while (win_poll(id, &ev) == 1) {} }

static bool api_wait_any(void)
{
    int bad[2] = { NO_WIN, NO_WIN };
    if (win_wait_any(NULL, 1, 0) != -1 || win_wait_any(bad, 0, 0) != -1 || win_wait_any(bad, WIN_WAIT_ANY_MAX + 1, 0) != -1 ||
        win_wait_any(bad, 2, 0) != -1) return false;            /* the last: an id listed twice */
    if (!win_available()) return true;
    int id[2] = { win_create("gtest any A", 80, 40), win_create("gtest any B", 80, 40) };
    if (id[0] < 0 || id[1] < 0) return false;
    bool ok = win_wait_any(id, 2, 1000) == id[0];               /* both have focus events: two ready windows */
    any_drain(id[0]);
    ok = ok && win_wait_any(id, 2, 1000) == id[1];
    any_drain(id[1]);
    uint32_t t0 = millis();
    ok = ok && win_wait_any(id, 2, 200) == 0 && millis() - t0 >= 150;      /* timeout */
    ok = ok && win_wait_any(id, 2, 0) == 0;
    int k = task_create("any", any_closer, (void *)(intptr_t)id[1], 4096, current_task->prio, NULL);
    ok = ok && k > 0 && win_wait_any(id, 2, 3000) == id[1];     /* woken by the close, which names it */
    any_drain(id[1]);
    struct win_event ev;
    ok = ok && win_wait(id[1], &ev, 0) == -1;
    any_drain(id[0]);                                           /* it got the focus back */
    ok = ok && win_wait_any(id, 1, 100) == 0;                   /* the other window stays usable */
    win_close(id[0]);
    win_close(id[1]);
    return ok;
}

static const struct { const char *name; bool (*fn)(void); } api_checks[] = {
    { "win_clip_get", api_clip_get }, { "win_clip_size", api_clip_size }, { "win_clip_set", api_clip_set },
    { "win_surface", api_surface }, { "win_present", api_present }, { "win_wait", api_wait },
    { "win_set_title", api_title }, { "win_set_menus", api_menus }, { "win_set_resizable", api_resizable },
    { "win_text_input", api_text }, { "win_close", api_close }, { "win_screen_size", api_screen },
    { "win_create", api_create }, { "win_begin_move", api_begin_move }, { "win_get_rect", api_get_rect },
    { "win_resize", api_resize }, { "win_create_ex", api_create_ex }, { "win_create_many", api_many }, { "win_raise", api_raise }, { "win_wait_any", api_wait_any },
    { "win_bottom", api_bottom },
};

/* only: run just the check of that name (NULL = all) */
static int api_test(const char *only)
{
    int run = 0, failed = 0;
    printf("gtest api: display %s\n", win_available() ? "yes" : "no");
    for (unsigned i = 0; i < sizeof(api_checks) / sizeof(api_checks[0]); i++) {
        if (only && strcmp(only, api_checks[i].name)) continue;
        printf("gtest api: %s ...\n", api_checks[i].name);
        bool ok = api_checks[i].fn();
        printf("gtest api: %s %s\n", api_checks[i].name, ok ? "ok" : "FAILED");
        run++;
        if (!ok) failed++;
    }
    if (!run) { printf("gtest: no such check: %s\n", only); return 1; }
    printf("gtest api: %d checks, %d failed\n", run, failed);
    return failed ? 1 : 0;
}

/* An empty window in the body color of the current theme, open until it is closed */
/* menus: a menu spec for win_set_menus(), or NULL */
/* One code point of the basic plane as UTF-8 */
static void put_cp(struct gfx_surface *s, int font, int x, int y, uint32_t cp, uint32_t color)
{
    char b[4] = { (char)(0xE0 | (cp >> 12)), (char)(0x80 | ((cp >> 6) & 63)), (char)(0x80 | (cp & 63)), 0 };
    gfx_text(s, font, x, y, b, color);
}

static int font_test(void)
{
    static const uint16_t singles[] = { 0x2190, 0x2191, 0x2192, 0x2193, 0x279c, 0x2026, 0x2022, 0x2013, 0x2014,
                                        0x2018, 0x2019, 0x201c, 0x201d, 0x25cf, 0x276f, 0x2713, 0x2717 };
    static const char *const sample[] = {
        "\xe2\x94\x8c\xe2\x94\x80 mc \xe2\x94\x80\xe2\x94\x80\xe2\x94\xac\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x90 \xe2\x95\x94\xe2\x95\x90\xe2\x95\x90\xe2\x95\xa6\xe2\x95\x90\xe2\x95\x97 \xe2\x95\xad\xe2\x94\x80\xe2\x94\x80\xe2\x95\xae",
        "\xe2\x94\x82 src   \xe2\x94\x82 12K\xe2\x94\x82 \xe2\x95\x91  \xe2\x95\x91 \xe2\x95\x91 \xe2\x94\x82ok\xe2\x94\x82",
        "\xe2\x94\x9c\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\xbc\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\xa4 \xe2\x95\xa0\xe2\x95\x90\xe2\x95\x90\xe2\x95\xac\xe2\x95\x90\xe2\x95\xa3 \xe2\x95\xb0\xe2\x94\x80\xe2\x94\x80\xe2\x95\xaf",
        "\xe2\x94\x94\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\xb4\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x98 \xe2\x95\x9a\xe2\x95\x90\xe2\x95\x90\xe2\x95\xa9\xe2\x95\x90\xe2\x95\x9d \xe2\x96\x88\xe2\x96\x93\xe2\x96\x92\xe2\x96\x91",
        "\xe2\x9e\x9c ~/src \xe2\x9d\xaf git status \xe2\x80\xa6 \xe2\x9c\x93 \xe2\x9c\x97 \xee\x82\xb0",
    };
    const int cw = gfx_font_advance(GFX_BODY), ch = gfx_font_height(GFX_BODY), pad = 8;
    int id = win_create("Font", 2 * pad + 34 * cw, 2 * pad + 18 * ch);
    if (id < 0) { printf("no display\n"); return 1; }
    struct gfx_surface s;
    win_surface(id, &s);
    bool dark = setting_get_int("ui.dark", 0) != 0;
    uint32_t fg = dark ? UI_DS_DARK_TEXT : UI_DS_LIGHT_TEXT;
    gfx_clear(&s, dark ? UI_DS_DARK_BG : UI_DS_LIGHT_BG);
    for (int f = GFX_BODY; f <= GFX_BOLD; f++) {                /* left: body, right: bold */
        int x0 = pad + f * 18 * cw;
        for (unsigned i = 0; i < sizeof(singles) / sizeof(singles[0]); i++) put_cp(&s, f, x0 + (int)(i % 16) * cw, pad + (int)(i / 16) * ch, singles[i], fg);
        for (uint32_t cp = 0x2500; cp <= 0x259f; cp++)          /* sixteen to a row, cell against cell */
            put_cp(&s, f, x0 + (int)(cp & 15) * cw, pad + (2 + (int)((cp - 0x2500) >> 4)) * ch, cp, fg);
    }
    for (unsigned i = 0; i < sizeof(sample) / sizeof(sample[0]); i++)       /* as a program would draw; the last character has no glyph */
        gfx_text(&s, GFX_BODY, pad, pad + (13 + (int)i) * ch, sample[i], fg);
    win_present(id);
    struct win_event ev;
    while (win_wait(id, &ev, 1000) >= 0) if (ev.type == WIN_EV_CLOSE) break;
    win_close(id);
    return 0;
}

static int frame_test(const char *title, int w, int h, const char *menus)
{
    int id = win_create(title, w, h);
    if (id < 0) { printf("no display\n"); return 1; }
    win_set_resizable(id);
    if (menus) win_set_menus(id, menus);
    struct win_event ev = { .type = WIN_EV_RESIZE };
    do {
        if (ev.type == WIN_EV_CLOSE) break;
        if (ev.type != WIN_EV_RESIZE) continue;             /* first pass, and after maximize or restore */
        struct gfx_surface s;
        win_surface(id, &s);
        gfx_clear(&s, setting_get_int("ui.dark", 0) ? UI_DS_DARK_BG : UI_DS_LIGHT_BG);
        win_present(id);
    } while (win_wait(id, &ev, 1000) >= 0);
    win_close(id);
    return 0;
}

/* The built-in app icons, laid out as on the design board: 64, 32 and 16 px beside each other, five per row */
static int icon_test(void)
{
    int id = win_create("Icons", 1040, 400 + 4 * 32 + 180);
    if (id < 0) { printf("no display\n"); return 1; }
    struct gfx_surface s;
    win_surface(id, &s);
    bool dark = setting_get_int("ui.dark", 0) != 0;
    gfx_clear(&s, dark ? UI_DS_DARK_DESKTOP : UI_DS_LIGHT_DESKTOP);
    for (int i = 0; icon12_name(i); i++) {                      /* every 12 px line icon with its name, eighteen to a row */
        int x = 16 + i % 18 * 56, y = 400 + i / 18 * 32;
        icon12(&s, icon12_name(i), x, y, dark ? UI_DS_DARK_TEXT : UI_DS_LIGHT_TEXT);
        gfx_text(&s, GFX_SMALL, x - 2, y + 12, icon12_name(i), dark ? UI_DS_DARK_DIM : UI_DS_LIGHT_DIM);
    }
    /* the file icons in their three sizes, each on a tile 20 px larger than the icon */
    static const struct { const char *icon; uint32_t tile; } files[] = { { "files", UI_DS_YELLOW }, { "edit", UI_DS_BLUE },
        { "key", UI_DS_GREEN }, { "note", UI_DS_TEAL }, { "zip", UI_DS_RED }, { "pic", UI_DS_PINK }, { "bin", UI_DS_YELLOW } };
    static const int sizes[] = { ICON20, ICON28, ICON36 };
    for (int k = 0, y = 400 + 4 * 32; k < 3; y += sizes[k] + 28, k++)
        for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
            int x = 16 + (int)i * 64, tile = sizes[k] + 20;
            gfx_rrect(&s, x, y, tile, tile, UI_DS_RADIUS, files[i].tile);
            icon_draw(&s, sizes[k], files[i].icon, x + 10, y + 10, UI_DS_APP_ICON_DARK);
        }
    const struct appicon_art *art = appicon_art();
    for (uint32_t i = 0; i <= art->count; i++) {                /* every system icon, then the letter tile */
        const char *name = i < art->count ? art->icons[i].id : "no-icon";
        int x = 16 + (int)(i % 8) * 128, y = 8 + (int)(i / 8) * 64;
        const void *icon = appicon_builtin(name);
        appicon_draw(&s, x, y, 48, icon, APPICON_BYTES, name, name);
        appicon_draw(&s, x + 56, y + 24, 24, icon, APPICON_BYTES, name, name);
        appicon_draw(&s, x + 88, y + 32, 16, icon, APPICON_BYTES, name, name);
    }
    win_present(id);
    struct win_event ev;
    while (win_wait(id, &ev, 1000) >= 0)
        if (ev.type == WIN_EV_CLOSE) break;
    win_close(id);
    return 0;
}

#ifdef INPUT_INJECT_TEST
#include "hal.h"

static uint32_t hex(const char *s)
{
    uint32_t v = 0;
    for (; *s; s++) v = v * 16 + (uint32_t)(*s <= '9' ? *s - '0' : (*s | 32) - 'a' + 10);
    return v;
}

/* gtest inj win <name> <rrggbb> [trusted|deaf|over=<id>|prompt=<id>]: a window filled with one color that prints every event
 * it gets. trusted: marks itself. private: keeps itself out of captures. password: has a password field
 * focused. tabs: tabs in the title bar and a "Close tab" item; tabsplain: tabs without it. over=<id>: a question of that window (win_set_over). prompt=<id>: such a question, marked trusted. deaf: never reads its events, so they stay in the queue. Ends when the window
 * is closed (gtest inj close <id>). */
static int inj_window(int argc, char **argv)
{
    const char *name = argv[3], *mode = argc > 5 ? argv[5] : "";
    struct win_opts o = { .size = sizeof(o), .title = name, .x = WIN_POS_AUTO, .y = WIN_POS_AUTO, .w = 200, .h = 120,
                          .flags = strncmp(mode, "tabs", 4) ? 0 : WIN_F_TITLE_TABS };
    int id = win_create_ex(&o);
    if (id < 0) { printf("win %s: no window\n", name); return 1; }
    if (!strcmp(mode, "tabs")) win_set_menus(id, "@tabs\nFile\n\tClose tab\tLeader+W");
    struct gfx_surface s;
    win_surface(id, &s);
    gfx_clear(&s, 0xFF000000u | hex(argv[4]));
    win_present(id);
    if (!strcmp(mode, "trusted")) printf("win %s trusted r=%d\n", name, win_set_trusted(id));
    if (!strcmp(mode, "private")) win_set_no_capture(id, true);
    if (!strcmp(mode, "password")) win_text_input(id, WIN_TEXT_PASSWORD);
    if (!strncmp(mode, "over=", 5)) win_set_over(id, atoi(mode + 5));
    if (!strncmp(mode, "prompt=", 7)) {
        win_set_over(id, atoi(mode + 7));
        printf("win %s trusted r=%d\n", name, win_set_trusted(id));
    }
    printf("win %s id=%d\n", name, id);
    struct win_event ev;
    if (!strcmp(mode, "deaf")) while (win_surface(id, &s) == 0) task_sleep(50);
    else while (win_wait(id, &ev, WIN_WAIT_FOREVER) > 0)
        printf("ev %s t=%d m=%02x b=%d d=%d x=%d y=%d k=%x c=%x\n", name, ev.type, ev.mods, ev.button, ev.down,
               (int)ev.x, (int)ev.y, (unsigned)ev.key, (unsigned)ev.ch);
    printf("win %s gone\n", name);
    return 0;
}

/* gtest inj shot [remote] [rrggbb]: checksum of a screenshot, how much of it is WIN_SHOT_BLANK, and where
 * the given color is (bounding box in screen pixels); then what bad arguments return */
static int inj_shot(int argc, char **argv)
{
    int sw, sh;
    win_screen_size(&sw, &sh);
    uint32_t flags = argc > 3 && !strcmp(argv[3], "remote") ? WIN_SHOT_REMOTE : 0;
    const char *want = argc > 3 + (int)flags ? argv[3 + flags] : NULL;
    uint32_t color = want ? hex(want) : 0, *px = kmalloc((size_t)(sw + 1) * sh * 4);
    if (!px) { printf("shot: out of memory\n"); return 1; }
    int r = win_screenshot(px, sw * 4, sw, sh, flags);
    uint32_t sum = 0;
    int blank = 0, n = 0, x0 = sw, y0 = sh, x1 = -1, y1 = -1;
    for (int y = 0; r == 0 && y < sh; y++) for (int x = 0; x < sw; x++) {
        uint32_t p = px[y * sw + x] & 0xFFFFFF;
        sum = sum * 31 + p;
        if (p == (WIN_SHOT_BLANK & 0xFFFFFF)) blank++;
        if (want && p == color) { n++; if (x < x0) x0 = x; if (y < y0) y0 = y; if (x > x1) x1 = x; if (y > y1) y1 = y; }
    }
    printf("shot r=%d remote=%d sum=%08x blank=%d of %d", r, (int)flags, (unsigned)sum, blank, sw * sh);
    if (want) printf(" color=%s n=%d box=%d,%d,%d,%d", want, n, x0, y0, x1, y1);
    printf("\n");
    /* a buffer of half the size with a wider pitch: only its 400 x 300 pixels may be written */
    int hw = sw / 2, hh = sh / 2, pitch = (hw + 3) * 4, over = 0, same = 0;
    for (int i = 0; i < (hw + 3) * (hh + 1); i++) px[i] = 0x12345678;
    int rs = win_screenshot(px, pitch, hw, hh, 0);
    for (int y = 0; y <= hh; y++) for (int x = 0; x < hw + 3; x++)
        if ((x >= hw || y == hh) && px[y * (hw + 3) + x] != 0x12345678) over++;
    uint32_t *full = px + (hw + 3) * (hh + 1);          /* compare with the same part of a full picture */
    if (win_screenshot(full, sw * 4, sw, sh - hh - 1, 0) == 0)
        for (int y = 0; y < hh - 1; y++) for (int x = 0; x < hw; x++) if (px[y * (hw + 3) + x] == full[y * sw + x]) same++;
    printf("shot small r=%d outside=%d same=%d of %d\n", rs, over, same, hw * (hh - 1));
    printf("shot bad: null=%d pitch=%d odd=%d size=%d flag=%d\n", win_screenshot(NULL, sw * 4, sw, sh, 0),
           win_screenshot(px, sw * 4 - 4, sw, sh, 0), win_screenshot(px, sw * 4 + 2, sw, sh, 0),
           win_screenshot(px, sw * 4, 0, sh, 0), win_screenshot(px, sw * 4, sw, sh, 2));
    kfree(px);
    return 0;
}

static int inj_main(int argc, char **argv)
{
    const char *c = argc > 2 ? argv[2] : "";
    int a[5] = { 0 };
    for (int i = 0; i < 5 && i + 3 < argc; i++) a[i] = atoi(argv[i + 3]);
    struct win_inject in = { 0 };
    if (!strcmp(c, "win") && argc > 4) return inj_window(argc, argv);
    else if (!strcmp(c, "shot")) return inj_shot(argc, argv);
    else if (!strcmp(c, "close")) { win_close(a[0]); printf("closed %d\n", a[0]); return 0; }
    else if (!strcmp(c, "trust")) { printf("trust %d r=%d\n", a[0], win_set_trusted(a[0])); return 0; }
    else if (!strcmp(c, "owntrust")) {              /* a window of this task, marked while "not system" is a[0] */
        int id = win_create("own", 100, 60);
        win_test_not_system = a[0];
        printf("owntrust notsystem=%d r=%d\n", a[0], win_set_trusted(id));
        win_test_not_system = 0;
        win_close(id);
        return 0;
    }
    else if (!strcmp(c, "session")) { win_test_session = a[0]; printf("session=%d\n", a[0]); return 0; }
    else if (!strcmp(c, "notsystem")) { win_test_not_system = a[0]; printf("notsystem=%d\n", a[0]); return 0; }
    else if (!strcmp(c, "dropped")) { printf("dropped=%u\n", (unsigned)win_inject_dropped()); return 0; }
    else if (!strcmp(c, "queue")) {
        int live, free_slots;
        win_test_queue_bytes(&live, &free_slots);
        printf("queue live=%d free=%d\n", live, free_slots);
        return 0;
    }
    else if (!strcmp(c, "burst") || !strcmp(c, "lockburst")) {
        /* burst <n> <evdev code>: n key presses and releases at once, with interrupts off so that the display
         * server (which runs before this shell) cannot drain the queue in between. lockburst: the same, and the
         * session locks before the display server can have handled any of them. */
        int ok = 0, full = 0, other = 0;
        bool lock = c[0] == 'l';
        irq_state_t f = arch_irq_save();
        for (int i = 0; i < a[0]; i++) {
            in = (struct win_inject){ .type = WIN_INJ_KEY, .code = (uint16_t)a[1], .down = (uint8_t)!(i & 1) };
            int r = win_inject(&in);
            if (r == 0) ok++; else if (r == WIN_INJ_FULL) full++; else other++;
        }
        if (lock) win_test_session = 2;
        arch_irq_restore(f);
        printf("%s ok=%d full=%d other=%d\n", c, ok, full, other);
        return 0;
    }
    else if (!strcmp(c, "ptr")) in = (struct win_inject){ .type = WIN_INJ_POINTER, .x = a[0], .y = a[1] };
    else if (!strcmp(c, "btn")) in = (struct win_inject){ .type = WIN_INJ_BUTTON, .code = (uint16_t)a[0], .down = (uint8_t)a[1] };
    else if (!strcmp(c, "key")) in = (struct win_inject){ .type = WIN_INJ_KEY, .code = (uint16_t)a[0], .down = (uint8_t)a[1] };
    else if (!strcmp(c, "scroll")) in = (struct win_inject){ .type = WIN_INJ_SCROLL, .y = a[0] };
    else if (!strcmp(c, "may")) in.type = WIN_INJ_TEST_MAY;
    else if (!strcmp(c, "raw"))                     /* raw <type> <down> <code> <x> <y>: anything, also invalid */
        in = (struct win_inject){ .type = (uint8_t)a[0], .down = (uint8_t)a[1], .code = (uint16_t)a[2], .x = a[3], .y = a[4] };
    else if (!strcmp(c, "null")) { printf("inj r=%d\n", win_inject(NULL)); return 0; }
    else { printf("gtest inj: unknown command\n"); return 1; }
    printf("inj r=%d\n", win_inject(&in));
    return 0;
}
#endif


#ifdef WIN_WAIT_TEST
/* gtest waitrace (only with SOC_CFLAGS=-DWIN_WAIT_TEST): the waiter list of win_wait.
 * 1. A window is destroyed while task W is between "no event" and its sleep, and task O waits for a window
 *    created right after. O runs first, takes what wake-ups there are and sleeps again; W must still return,
 *    and before O's window is closed. Until W has left, its slot must not take a new window.
 * 2. A task killed while asleep must not keep its window's slot.
 * 3. One task more than WIN_MAX_WAITERS gets -1 at once; a killed waiter's place is free again.
 * 4. A waiter is woken by an event and killed before it runs: the other waiter of the window still gets it.
 *    (On one core the victim is surely not running yet: both waiters are less important than this task.) */
extern volatile uint32_t win_test_wait_gap_ms;
#define WR_TASKS (WIN_MAX_WAITERS + 2)
static volatile int wr_id[WR_TASKS], wr_result[WR_TASKS];   /* result 99: has not returned */
static volatile int wr_events[WR_TASKS];                    /* events this waiter has taken */
static int wr_task[WR_TASKS];                               /* 0: not running */
static bool wr_failed;

static void wr_waiter(void *arg)
{
    int k = (int)(intptr_t)arg, r;
    struct win_event ev;
    while ((r = win_wait(wr_id[k], &ev, WAIT_FOREVER)) == 1) wr_events[k]++;
    wr_result[k] = r;
}

static void wr_start_prio(int k, int win, int prio)
{
    wr_id[k] = win; wr_result[k] = 99; wr_events[k] = 0;
    wr_task[k] = task_create("wr", wr_waiter, (void *)(intptr_t)k, 8192, prio, NULL);
    if (wr_task[k] <= 0) { wr_task[k] = 0; wr_failed = true; printf("waitrace: no task\n"); }
}

static void wr_start(int k, int win) { wr_start_prio(k, win, current_task->prio); }


static void wr_kill(int k)
{
    if (wr_task[k] && wr_result[k] == 99) task_kill(wr_task[k]);
    wr_task[k] = 0;
}

static void wr_check(const char *what, bool ok)
{
    printf("waitrace: %s: %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) wr_failed = true;
}

/* A waiter in win_wait_any on two windows: takes what they have until it is told of one that is gone, and
 * leaves that one's id in wr_result[k] */
static int wr_pair[WR_TASKS][2];

static void wr_any_waiter(void *arg)
{
    int k = (int)(intptr_t)arg, r;
    struct win_event ev;
    while ((r = win_wait_any(wr_pair[k], 2, WAIT_FOREVER)) > 0) {
        int got;
        while ((got = win_poll(r, &ev)) == 1) wr_events[k]++;
        if (got < 0) break;
    }
    wr_result[k] = r;
}

static void wr_start_any(int k, int a, int b)
{
    wr_pair[k][0] = a; wr_pair[k][1] = b; wr_result[k] = 99; wr_events[k] = 0;
    wr_task[k] = task_create("wr", wr_any_waiter, (void *)(intptr_t)k, 8192, current_task->prio, NULL);
    if (wr_task[k] <= 0) { wr_task[k] = 0; wr_failed = true; printf("waitrace: no task\n"); }
}

/* Can WIN_MAX_WAITERS tasks sleep on window a, that is, is none of its places taken? */
static bool wr_all_places_free(int a)
{
    for (int k = 0; k < WIN_MAX_WAITERS; k++) wr_start(k, a);
    task_sleep(150);
    bool all = true;
    for (int k = 0; k < WIN_MAX_WAITERS; k++) all = all && wr_result[k] == 99;
    for (int k = 0; k < WIN_MAX_WAITERS; k++) wr_kill(k);
    task_sleep(50);
    return all;
}

static void wr_wait_any(void)
{
    struct win_event ev;
    int a = win_create("waitany A", 200, 120), b = win_create("waitany B", 200, 120);

    win_test_wait_gap_ms = 600;                 /* between "nothing there" and the sleep */
    while (win_poll(a, &ev) == 1 || win_poll(b, &ev) == 1) {}
    wr_start_any(0, a, b);
    task_sleep(150);
    win_close(b);
    win_test_wait_gap_ms = 0;
    task_sleep(900);
    wr_check("wait_any: a window closed just before the sleep is named", wr_result[0] == b);
    wr_kill(0);

    b = win_create("waitany B", 200, 120);
    wr_start_any(0, a, b);
    task_sleep(150);
    wr_kill(0);                                 /* asleep, entered on both windows */
    task_sleep(50);
    wr_check("wait_any: a killed waiter leaves every place of the first window free", wr_all_places_free(a));
    wr_check("wait_any: and of the second", wr_all_places_free(b));

    while (win_poll(a, &ev) == 1 || win_poll(b, &ev) == 1) {}
    int ids[2] = { a, b };
    bool timed_out = true;
    for (int i = 0; i < 2 * WIN_MAX_WAITERS; i++) timed_out = timed_out && win_wait_any(ids, 2, 20) == 0;
    wr_check("wait_any: it times out as often as it is asked", timed_out);
    wr_check("wait_any: a wait that timed out leaves its places free", wr_all_places_free(a) && wr_all_places_free(b));

    win_close(a);
    win_close(b);
    task_sleep(100);
}

static int waitrace_test(void)
{
    wr_failed = false;
    if (!win_available()) { printf("no display\n"); return 1; }
    int windows0 = gui_window_count();

    int a = win_create("waitrace A", 200, 120);
    win_test_wait_gap_ms = 600;
    wr_start(0, a);
    task_sleep(150);                            /* W has taken A's focus event and sits in the gap */
    win_close(a);
    int b = win_create("waitrace B", 200, 120);
    win_test_wait_gap_ms = 0;
    wr_start(1, b);
    task_sleep(900);                            /* W has left the gap */
    wr_check("new waiter first: the old window's waiter returns", wr_result[0] == -1);
    wr_check("new waiter first: the new one sleeps on", b >= 0 && wr_result[1] == 99);
    win_close(b);
    task_sleep(200);
    wr_check("new waiter first: it returns when its window closes", wr_result[1] == -1);
    wr_kill(0); wr_kill(1);

    int c = win_create("waitrace C", 200, 120);
    wr_start(0, c);
    task_sleep(100);                            /* asleep */
    wr_kill(0);
    task_sleep(50);
    win_close(c);
    wr_check("waiter killed while asleep: its window is gone", gui_window_count() == windows0);

    int e = win_create("waitrace E", 200, 120);
    for (int k = 0; k < WIN_MAX_WAITERS; k++) wr_start(k, e);
    task_sleep(100);
    wr_start(WIN_MAX_WAITERS, e);
    task_sleep(100);
    wr_check("one waiter too many gets -1", wr_result[WIN_MAX_WAITERS] == -1);
    wr_kill(0);
    wr_start(WIN_MAX_WAITERS + 1, e);
    task_sleep(100);
    wr_check("a killed waiter's place is taken again", wr_result[WIN_MAX_WAITERS + 1] == 99);
    win_close(e);
    task_sleep(200);
    bool all = wr_result[WIN_MAX_WAITERS + 1] == -1;
    for (int k = 1; k < WIN_MAX_WAITERS; k++) all = all && wr_result[k] == -1;
    wr_check("every waiter of a closed window returns", all);
    for (int k = 0; k < WR_TASKS; k++) wr_kill(k);
    int g = win_create("waitrace G", 200, 120);
    wr_start_prio(0, g, current_task->prio - 1);
    wr_start_prio(1, g, current_task->prio - 1);
    task_sleep(100);                            /* both asleep */
    int victim = wr_task[0] < wr_task[1] ? 0 : 1, other = 1 - victim;    /* one wake-up would go to the first */
    int seen = wr_events[other];
    int f = win_create("waitrace F", 200, 120);     /* takes the focus: one event for G */
    wr_kill(victim);
    task_sleep(100);
    wr_check("a woken waiter is killed: the other one gets the event", f >= 0 && wr_events[other] > seen);
    win_close(f);
    win_close(g);
    task_sleep(200);
    wr_check("the other one returns when its window closes", wr_result[other] == -1);
    wr_kill(other);

    wr_wait_any();

    wr_check("no window is left behind", gui_window_count() == windows0);

    printf("waitrace: %s\n", wr_failed ? "FAILED" : "all ok");
    return wr_failed ? 1 : 0;
}
#endif

/* gtest slow <ms>: a red window that takes <ms> to redraw after a resize, for the test of what the screen
 * shows in that time */
static int slow_test(int ms)
{
    int id = win_create("slow", 300, 200);
    if (id < 0) { printf("no display\n"); return 1; }
    win_set_resizable(id);
    struct win_event ev = { .type = WIN_EV_RESIZE };
    do {
        if (ev.type == WIN_EV_CLOSE) break;
        if (ev.type != WIN_EV_RESIZE) continue;             /* first pass, and every new size */
        if (ev.x) task_sleep((uint32_t)ms);
        struct gfx_surface s;
        if (win_surface(id, &s)) break;
        gfx_clear(&s, GFX_RGB(255, 0, 0));
        win_present(id);
    } while (win_wait(id, &ev, WIN_WAIT_FOREVER) > 0);
    win_close(id);
    return 0;
}

/* gtest leave: WIN_EV_MOUSE_LEAVE, with injected input. Needs a signed in session and ends with the screen
 * locked. Prints one line per case and "leave: all ok". */
static bool lv_failed;
static int lv_moves, lv_after_up;           /* of the last lv_count */

static void lv_settle(void) { task_sleep(150); }
static void lv_move(int x, int y)
{
    struct win_inject e = { .type = WIN_INJ_POINTER, .x = x, .y = y };
    win_inject(&e);
    lv_settle();
}
static void lv_button(int down)
{
    struct win_inject e = { .type = WIN_INJ_BUTTON, .code = 1, .down = (uint8_t)down };
    win_inject(&e);
    lv_settle();
}

/* Empties the queue of 'id'; returns how many MOUSE_LEAVE were in it */
static int lv_count(int id)
{
    struct win_event ev;
    int leaves = 0;
    bool up = false;
    lv_moves = lv_after_up = 0;
    while (win_poll(id, &ev) == 1) {
        if (ev.type == WIN_EV_MOUSE_LEAVE) { leaves++; if (up) lv_after_up++; }
        if (ev.type == WIN_EV_MOUSE_MOVE) lv_moves++;
        if (ev.type == WIN_EV_MOUSE_UP) up = true;
    }
    return leaves;
}

static void lv_check(const char *what, bool ok)
{
    printf("leave: %s: %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) lv_failed = true;
}

static int lv_window(const char *title, int x, int y)
{
    struct win_opts o = { .size = sizeof(o), .title = title, .x = x, .y = y, .w = 200, .h = 160 };
    int id = win_create_ex(&o);
    lv_settle();
    return id;
}

/* A move, a release and a wheel step of window 'id' say that Ctrl is held, and keep the mark of injected input.
 * Moves made with different modifiers are not merged: the newest says what is held now. The pointer is over the
 * window at (x, y). */
static void lv_modifiers(int id, int x, int y)
{
    struct win_inject ctrl = { .type = WIN_INJ_KEY, .code = 29, .down = 1 }, wheel = { .type = WIN_INJ_SCROLL, .y = 1 };
    lv_move(x, y);
    lv_count(id);
    win_inject(&ctrl);
    lv_settle();
    lv_move(x + 1, y);
    lv_button(1);
    lv_button(0);
    win_inject(&wheel);
    lv_settle();
    bool move = false, up = false, scroll = false;
    struct win_event ev;
    while (win_poll(id, &ev) == 1) {
        bool held = ev.mods == (WIN_MOD_CTRL | WIN_EV_INJECTED);
        if (ev.type == WIN_EV_MOUSE_MOVE) move = held;
        if (ev.type == WIN_EV_MOUSE_UP) up = held;
        if (ev.type == WIN_EV_SCROLL) scroll = held;
    }
    ctrl.down = 0;
    win_inject(&ctrl);
    lv_settle();
    lv_check("a move carries the modifiers", move);
    lv_check("a release carries the modifiers", up);
    lv_check("a wheel step carries the modifiers", scroll);

    /* two moves that wait together in the queue, Ctrl released between them */
    ctrl.down = 1;
    win_inject(&ctrl);
    lv_settle();
    lv_move(x, y);
    ctrl.down = 0;
    win_inject(&ctrl);
    lv_settle();
    lv_move(x + 1, y);
    int moves = 0;
    uint8_t first = 0, last = 0;
    while (win_poll(id, &ev) == 1) {
        if (ev.type != WIN_EV_MOUSE_MOVE) continue;
        if (!moves++) first = ev.mods;
        last = ev.mods;
    }
    lv_check("moves with other modifiers stay apart", moves == 2 && first == (WIN_MOD_CTRL | WIN_EV_INJECTED));
    lv_check("the newest move has the newest modifiers", last == WIN_EV_INJECTED);
}

static int leave_test(void)
{
    lv_failed = false;
    if (session_state() != SESSION_ACTIVE) { printf("leave: sign in first\n"); return 1; }
    int a = lv_window("leave A", 100, 100), b = lv_window("leave B", 450, 100);
    struct win_rect r;
    if (a < 0 || b < 0 || win_get_rect(a, &r)) { printf("leave: no window\n"); return 1; }
    int top = 26, ax = r.x + 100, ay = r.y + top + 80, bx = ax + 350;       /* in the client areas of A and B */
    int desk_x = 380, desk_y = 450;

    lv_move(ax, ay); lv_count(a);
    lv_move(desk_x, desk_y);
    lv_check("to the desktop: once", lv_count(a) == 1);
    lv_move(desk_x + 20, desk_y);
    lv_check("further over the desktop: none", lv_count(a) == 0);

    lv_modifiers(a, ax, ay);

    lv_move(ax, ay); lv_count(a);
    lv_move(ax, r.y + 10);
    lv_check("to the title bar", lv_count(a) == 1);
    lv_move(ax, ay); lv_count(a);
    lv_move(ax, 8);
    lv_check("to the top bar", lv_count(a) == 1);

    lv_move(ax, ay); lv_count(a); lv_count(b);
    lv_move(bx, ay);
    int from_a = lv_count(a), at_b = lv_count(b), moves = lv_moves;
    lv_check("to another window: the old one only", from_a == 1 && at_b == 0 && moves > 0);

    lv_move(ax, ay); lv_count(a);
    int c = lv_window("leave C", 120, 110);                                 /* covers the pointer */
    lv_check("a window opens under a still pointer", lv_count(a) == 1);
    lv_check("the new window was never pointed at: none", lv_count(c) == 0);
    win_close(c);
    lv_settle();
    lv_check("a window closes over another that was not told: none", lv_count(a) == 0);

    int d = lv_window("leave D", 140, 120);
    win_raise(a);                                                           /* A in front again */
    lv_move(desk_x, desk_y); lv_move(ax, ay);                               /* a move that tells A */
    lv_count(a); lv_count(d);
    win_raise(d);
    lv_settle();
    lv_check("another window is raised over it", lv_count(a) == 1 && lv_count(d) == 0);
    win_close(d);
    lv_settle();

    lv_move(r.x + 190, ay); lv_count(a);
    win_resize(a, 120, 160);                                                /* the pointer is now outside */
    lv_settle();
    lv_check("resized away from the pointer", lv_count(a) == 1);
    win_resize(a, 200, 160);
    lv_settle();

    lv_move(ax, r.y + top + 4); lv_count(a);
    win_set_menus(a, "@leave\nFile\n\tQuit");                                /* the menus are in the top bar */
    lv_settle();
    lv_check("menus take no room in the window: none", lv_count(a) == 0);
    win_set_menus(a, "@leave");
    lv_settle();

    lv_move(ax, ay); lv_count(a);
    lv_button(1);
    lv_move(desk_x, desk_y);
    lv_check("button held, outside: not yet", lv_count(a) == 0);
    lv_button(0);
    int n = lv_count(a);
    lv_check("released outside: once, after the release", n == 1 && lv_after_up == 1);

    lv_move(ax, ay); lv_count(a);
    lv_button(1);
    lv_move(desk_x, desk_y);
    lv_move(ax, ay);
    lv_button(0);
    lv_check("dragged out and released inside: none", lv_count(a) == 0);

    lv_move(bx, ay); lv_count(a); lv_count(b);
    win_close(b);
    lv_settle();
    lv_check("a closed window is sent nothing", win_get_rect(b, &r) == -1 && lv_count(a) == 0);

    lv_move(ax, ay); lv_count(a);
    session_lock();
    lv_settle();
    lv_check("the screen is locked: once", lv_count(a) == 1);
    lv_settle();
    lv_check("and nothing more while locked", lv_count(a) == 0);
    win_close(a);
    printf("leave: %s\n", lv_failed ? "FAILED" : "all ok");
    return lv_failed ? 1 : 0;
}

/* gtest theme: WIN_EV_THEME with two windows. Changes ui.dark and ui.accent and puts them back. Needs a signed
 * in, unlocked session (windows are not told while the screen is locked). Prints one line per case and
 * "theme: all ok". */
static bool th_failed;

struct th_seen { int events, dark; uint32_t accent; };

static struct th_seen th_drain(int id)
{
    struct th_seen t = { 0, -1, 0 };
    struct win_event ev;
    while (win_poll(id, &ev) == 1)
        if (ev.type == WIN_EV_THEME) { t.events++; t.dark = ev.down; t.accent = ev.key; }
    return t;
}

static void th_expect(const char *what, const int *id, int events, int dark, int accent_at)
{
    task_sleep(400);                            /* the display server composes, then tells the windows */
    for (int i = 0; i < 2; i++) {
        struct th_seen t = th_drain(id[i]);
        bool ok = t.events == events && (!events || (t.dark == dark && t.accent == (setting_accent_for(accent_at) & 0xFFFFFFu)));
        if (!ok) th_failed = true;
        printf("theme: %s %s, window %d: %d event(s) dark %d accent %06x\n", ok ? "ok" : "FAIL", what, i + 1,
               t.events, t.dark, (unsigned)t.accent);
    }
}

static int theme_test(void)
{
    int dark0 = setting_get_int("ui.dark", 0), accent0 = setting_get_int("ui.accent", 0);
    int id[2] = { win_create("gtest theme 1", 160, 80), win_create("gtest theme 2", 160, 80) };
    if (id[0] < 0 || id[1] < 0) { printf("theme: no display\n"); return 1; }
    setting_set_int("ui.dark", 0);
    setting_set_int("ui.accent", 0);
    task_sleep(400);
    th_drain(id[0]);
    th_drain(id[1]);
    th_failed = false;
    setting_set_int("ui.dark", 1);
    th_expect("dark on", id, 1, 1, 0);
    setting_set_int("ui.dark", 1);
    setting_set_int("mouse.double_click_ms", setting_get_int("mouse.double_click_ms", 400));
    setting_set_int("gtest.other", 7);
    th_expect("no change, no event", id, 0, 0, 0);
    setting_set_int("ui.accent", 1);
    th_expect("accent", id, 1, 1, 1);
    for (int i = 0; i < 6; i++) {               /* not read in between: one must wait, with the latest */
        setting_set_int("ui.dark", i & 1);
        setting_set_int("ui.accent", 2 + (i & 1));
        task_sleep(100);
    }
    th_expect("changes pile up into one", id, 1, 1, 3);
    setting_set_int("ui.dark", dark0);
    setting_set_int("ui.accent", accent0);
    win_close(id[0]);
    win_close(id[1]);
    printf(th_failed ? "theme: FAILED\n" : "theme: all ok\n");
    return th_failed;
}

/* gtest winlist: run it as the signed-in user. "gtest winlist other": run it as another user, who is told
 * nothing.
 *
 * gtest winlist: the display server's list of open windows and WIN_EV_WINDOWS with two windows (win_list() is
 * made of these; user/tests/winlist.c calls it). Needs a signed in, unlocked session and no
 * other change of windows while it runs. Prints "winlist: all ok" at the end. */
static bool wl_failed;

static void wl_check(const char *what, bool ok)
{
    printf("winlist: %s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) wl_failed = true;
}

static int wl_events(int id)
{
    struct win_event ev;
    int n = 0;
    task_sleep(400);                            /* the display server tells the windows on its next turn */
    while (win_poll(id, &ev) == 1) n += ev.type == WIN_EV_WINDOWS;
    return n;
}

static const struct win_view *wl_find(const struct win_view *list, int n, int id)
{
    for (int i = 0; i < n; i++) if (list[i].id == id) return &list[i];
    return NULL;
}

/* gtest thumbs: win_picture() and win_set_no_capture(); run it as the signed-in user. */
static int thumbs_test(void)
{
    static uint32_t pic[WIN_THUMB_SIDE * WIN_THUMB_SIDE];
    int uid = current_task->uid, w = 0, h = 0;
    int a = win_create("gtest thumbs", 160, 80), q = win_create("gtest question", 100, 60);
    struct gfx_surface s;
    if (a < 0 || q < 0 || win_surface(a, &s)) { printf("thumbs: no display\n"); return 1; }
    wl_failed = false;
    gfx_clear(&s, GFX_RGB(200, 100, 40));
    win_present(a);
    task_sleep(100);
    wl_check("a picture", win_picture(uid, a, pic, &w, &h) == 0);
    wl_check("reduced four times", w == 40 && h == 20 && (pic[0] & 0xFFFFFF) == 0xC86428);
    wl_check("one copy a frame", win_picture(uid, q, pic, &w, &h) == WIN_THUMB_LATER);
    gfx_clear(&s, GFX_RGB(0, 0, 0));
    win_present(a);
    wl_check("the same picture within a second", win_picture(uid, a, pic, &w, &h) == 0 && (pic[0] & 0xFFFFFF) == 0xC86428);
    win_set_no_capture(a, true);
    wl_check("private: none, not even the cached one", win_picture(uid, a, pic, &w, &h) == WIN_THUMB_REFUSED);
    win_set_no_capture(a, false);
    wl_check("still none before the next present", win_picture(uid, a, pic, &w, &h) == WIN_THUMB_REFUSED);
    win_present(a);
    task_sleep(100);
    wl_check("again after it", win_picture(uid, a, pic, &w, &h) == 0 && (pic[0] & 0xFFFFFF) == 0);
    win_set_over(q, a);
    win_set_no_capture(q, true);
    task_sleep(100);
    wl_check("a private question hides its window", win_picture(uid, a, pic, &w, &h) == WIN_THUMB_REFUSED);
    wl_check("another user gets none", win_picture(uid + 1, a, pic, &w, &h) == WIN_THUMB_REFUSED);
    win_set_no_capture(q, false);
    win_present(q);
    task_sleep(100);
    wl_check("again without the question's mark", win_picture(uid, a, pic, &w, &h) == 0);
    win_set_no_capture(a, true);                /* marked once, and no cached picture */
    win_set_no_capture(a, false);
    win_present(a);
    task_sleep(100);
    win_resize(a, 200, 100);                    /* marked once: the held picture is not given */
    wl_check("marked once, resize held: later", win_picture(uid, a, pic, &w, &h) == WIN_THUMB_LATER);
    win_set_trusted(q);
    task_sleep(100);
    wl_check("a system question is up: none", win_picture(uid, a, pic, &w, &h) == WIN_THUMB_REFUSED);
    win_close(q);
    win_close(a);
    printf(wl_failed ? "thumbs: FAILED\n" : "thumbs: all ok\n");
    return wl_failed;
}

#define LIST_ROOM 32            /* more windows than these tests open */
static int winlist_other_test(void)
{
    static struct win_view list[LIST_ROOM];
    int uid = current_task->uid;
    int a = win_create("gtest other", 160, 80);
    if (a < 0) { printf("winlist: no display\n"); return 1; }
    wl_failed = false;
    struct win_watch watch = { SBX_APP_SYSTEM, "gtest" };
    wl_check("another user is told no window", win_views(uid, list, LIST_ROOM, &watch) == 0);
    win_resize(a, 180, 90);
    wl_check("another user gets no event", wl_events(a) == 0);
    win_close(a);
    printf(wl_failed ? "winlist other: FAILED\n" : "winlist other: all ok\n");
    return wl_failed;
}

static int winlist_test(void)
{
    static struct win_view list[LIST_ROOM];
    int uid = current_task->uid;
    int a = win_create("gtest list 1", 160, 80), b = win_create("gtest list 2", 200, 90);
    if (a < 0 || b < 0) { printf("winlist: no display\n"); return 1; }
    wl_failed = false;
    task_sleep(400);
    wl_check("no event before the first call", wl_events(a) == 0);
    struct win_watch watch = { SBX_APP_SYSTEM, "gtest" };
    int n = win_views(uid, list, LIST_ROOM, &watch);
    const struct win_view *x = wl_find(list, n, a), *y = wl_find(list, n, b);
    wl_check("both windows are listed", x && y);
    if (x && y) {
        wl_check("sizes", x->w == 160 && x->h == 80 && y->w == 200 && y->h == 90);
        wl_check("the newer window is active", !x->active && y->active && !x->minimized);
        wl_check("app id", !strcmp(x->app, "gtest"));
    }
    wl_check("nothing changed, no event", wl_events(a) == 0);
    win_resize(b, 220, 100);
    wl_check("one event for a resize", wl_events(a) == 1);
    win_resize(b, 230, 100);
    task_sleep(200);
    win_resize(b, 240, 100);
    wl_check("two changes, one waiting event", wl_events(a) == 1);
    win_close(b);
    wl_check("one event for a close", wl_events(a) == 1);
    n = win_views(uid, list, LIST_ROOM, NULL);
    wl_check("the closed window is gone", !wl_find(list, n, b) && wl_find(list, n, a));
    wl_check("a short buffer", win_views(uid, list, 0, NULL) == 0);
    wl_check("no window of another user", win_views(uid + 1, list, LIST_ROOM, NULL) == 0);
    int c = win_create("gtest list 3", 120, 60);
    wl_check("an event for a new window", wl_events(a) == 1);
    wl_events(c);
    win_resize(a, 200, 90);
    wl_check("a window created after the call is told too", wl_events(c) == 1);
    win_close(c);
    win_close(a);
    printf(wl_failed ? "winlist: FAILED\n" : "winlist: all ok\n");
    return wl_failed;
}

/* ---- gtest full ---- each key does one thing and prints one line, which tools/fullscreen-test.py reads. */
static void full_paint(int id)
{
    struct gfx_surface s;
    if (win_surface(id, &s)) return;
    gfx_clear(&s, GFX_RGB(0, 120, 90));
    win_present(id);
}

static int full_test(void)
{
    int id = win_create("Full", 360, 220);
    if (id < 0) { printf("no display\n"); return 1; }
    win_set_resizable(id);
    full_paint(id);
    printf("full: nopress %d\n", win_set_fullscreen(id, 1));
    struct win_event ev;
    int got;
    while ((got = win_wait(id, &ev, 1000)) >= 0) {
        if (!got) continue;
        if (ev.type == WIN_EV_CLOSE) break;
        if (ev.type == WIN_EV_RESIZE) { full_paint(id); printf("full: size %dx%d\n", (int)ev.x, (int)ev.y); }
        if (ev.type == WIN_EV_MOUSE_DOWN) printf("full: click\n");
        if (ev.type != WIN_EV_CHAR) continue;
        if (ev.ch == 'f') {                             /* enter, and ask again */
            int r = win_set_fullscreen(id, 1), again = win_set_fullscreen(id, 1);
            printf("full: enter %d again %d is %d\n", r, again, win_is_fullscreen(id));
        } else if (ev.ch == 'o') {                      /* a press that is too old */
            task_sleep(1300);
            printf("full: old %d\n", win_set_fullscreen(id, 1));
        } else if (ev.ch == 'u') {                      /* one press, one entry */
            int r = win_set_fullscreen(id, 1), off = win_set_fullscreen(id, 0), twice = win_set_fullscreen(id, 1);
            printf("full: once %d off %d twice %d\n", r, off, twice);
        } else if (ev.ch == 'x') {
            printf("full: now %d hide %d\n", win_is_fullscreen(id), win_hide_pointer(id));
        } else if (ev.ch == 'n') {                      /* another window takes the focus */
            win_set_fullscreen(id, 1);
            int other = win_create("Other", 200, 100);
            printf("full: focusloss is %d\n", win_is_fullscreen(id));
            win_close(other);
        } else if (ev.ch == 'p') {                      /* a prompt of the system */
            win_set_fullscreen(id, 1);
            int prompt = win_create("Prompt", 200, 100);
            win_set_trusted(prompt);
            printf("full: prompt is %d enter %d\n", win_is_fullscreen(id), win_set_fullscreen(id, 1));
            win_close(prompt);
        } else if (ev.ch == 't') {                      /* a notification while full screen */
            win_set_fullscreen(id, 1);
            notify_system("Full screen test", "This card must not show.");
            printf("full: notified\n");
        } else if (ev.ch == 'q') {                      /* the window closes while full screen */
            win_set_fullscreen(id, 1);
            task_sleep(500);
            break;
        } else if (ev.ch == 'l') {                      /* the lock screen; the last key of the test */
            win_set_fullscreen(id, 1);
            session_lock();
            printf("full: locked is %d enter %d\n", win_is_fullscreen(id), win_set_fullscreen(id, 1));
        }
    }
    win_close(id);
    return 0;
}

APP(gtest, "[api [call] | full | win <title> <w> <h> | menu | icons | font | leave | theme | winlist | thumbs]", "GUI smoke test; api: call the window API without a window; win: an empty window; menu: one with a menu; icons: the app icons; font: the terminal characters; theme: the theme event; winlist: the list of open windows; thumbs: small pictures of them")
{
    if (argc == 2 && !strcmp(argv[1], "icons")) return icon_test();
    if (argc == 2 && !strcmp(argv[1], "font")) return font_test();
#ifdef WIN_WAIT_TEST
    if (argc == 2 && !strcmp(argv[1], "waitrace")) return waitrace_test();
#endif
    if (argc > 1 && !strcmp(argv[1], "api")) return api_test(argc > 2 ? argv[2] : NULL);
    if (argc == 3 && !strcmp(argv[1], "slow")) return slow_test(atoi(argv[2]));
    if (argc == 2 && !strcmp(argv[1], "leave")) return leave_test();
    if (argc == 2 && !strcmp(argv[1], "full")) return full_test();
    if (argc == 2 && !strcmp(argv[1], "theme")) return theme_test();
    if (argc == 2 && !strcmp(argv[1], "winlist")) return winlist_test();
    if (argc == 2 && !strcmp(argv[1], "thumbs")) return thumbs_test();
    if (argc == 3 && !strcmp(argv[1], "winlist") && !strcmp(argv[2], "other")) return winlist_other_test();
#ifdef INPUT_INJECT_TEST
    if (argc > 1 && !strcmp(argv[1], "inj")) return inj_main(argc, argv);
#endif
    if (argc == 5 && !strcmp(argv[1], "win")) return frame_test(argv[2], atoi(argv[3]), atoi(argv[4]), NULL);
    if (argc == 2 && !strcmp(argv[1], "menu"))
        return frame_test("Menu", 360, 240, "@gtest\nItem\n\tOpen\n\tOpen with...\n\t-\n\tCopy\tCtrl+C\n\tCut\tCtrl+X\n"
                          "\t!Paste\tCtrl+V\n\tRename\tF2\n\t-\n\tDelete\tDel\n"
                          "View\n\tHidden files\t\tc\n\tDetails\tCtrl+2\tu");
    if (argc > 1) return USAGE;
    int id = win_create("Hello, MeoOS", 360, 220);
    if (id < 0) { printf("no display\n"); return 1; }
    struct gfx_surface s;
    win_surface(id, &s);
    gfx_clear(&s, GFX_RGB(255, 255, 255));
    gfx_text(&s, GFX_BOLD, 20, 20, "Xin chào, MeoOS!", GFX_RGB(28, 28, 30));
    gfx_text(&s, GFX_BODY, 20, 48, "Tiếng Việt: ăâêôơư — Đường phố", GFX_RGB(60, 60, 67));
    gfx_rrect(&s, 20, 90, 120, 36, 8, GFX_RGB(10, 132, 255));
    gfx_text(&s, GFX_BOLD, 40, 99, "Button", GFX_RGB(255, 255, 255));
    gfx_rrect_border(&s, 160, 90, 160, 36, 8, 2, GFX_RGB(10, 132, 255));
    gfx_line(&s, 20, 160, 320, 190, 3, GFX_RGB(255, 59, 48));
    win_present(id);
    struct win_event ev;
    int n = 0;
    while (win_wait(id, &ev, 1000) >= 0) {
        if (ev.type == WIN_EV_CLOSE) break;
        if (ev.type == WIN_EV_MOUSE_DOWN) { n++; printf("click %d,%d (%d)\n", (int)ev.x, (int)ev.y, n); }
    }
    win_close(id);
    return 0;
}

/* guistress: create and destroy windows in a loop and report heap use (leak check) */
APP(guistress, "[rounds]", "stress test of the window system")
{
    int rounds = argc > 1 ? atoi(argv[1]) : 100;
    size_t total, used0, used1, big;
    uint32_t blocks;
    heap_stats(&total, &used0, &big, &blocks);
    for (int i = 0; i < rounds; i++) {
        int id = win_create("stress", 200 + (i % 7) * 20, 120);
        if (id < 0) { printf("create failed at round %d\n", i); return 1; }
        struct gfx_surface s;
        win_surface(id, &s);
        gfx_clear(&s, GFX_RGB(i * 3 & 255, 128, 200));
        win_present(id);
        task_sleep(5);
        win_close(id);
    }
    task_sleep(200);
    heap_stats(&total, &used1, &big, &blocks);
    printf("guistress: %d rounds, heap used before %u after %u bytes\n", rounds, (unsigned)used0, (unsigned)used1);
    return 0;
}

/* rotest: try to overwrite the running system image (code and read-only data). The MMU maps it read-only,
 * so this app is stopped by a fault and the system carries on. */
APP(rotest, "", "show that the system image is read-only")
{
    printf("writing to the kernel's read-only data at %p ...\n", (const void *)&gfx_fonts[0]);
    *(volatile char *)(uintptr_t)&gfx_fonts[0] = 1;
    printf("rotest: the write SUCCEEDED (the system image is NOT read-only)\n");
    return 1;
}
