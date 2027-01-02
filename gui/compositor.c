/* Display server: draws the desktop (flat background, top bar, windows, popups), routes
 * keyboard and pointer input to windows and implements the calls of include/win.h.
 * One task ("gui", started by init as a service) does all drawing; apps only touch their own pixels.
 * Windows whose app has ended are removed here, so a crashing app never leaves a dead window behind. */
#include "c3os.h"
#include "winscale.h"
#include "win.h"
#include "vinput.h"
#include "settings.h"
#include "guiperf.h"
#include "uitheme.h"
#include "notify.h"
#include "monocypher.h"             /* crypto_wipe: clearing that the compiler may not remove */
#include "sandbox.h"
#include "proc.h"
#include "keymap.h"
#include "hotkeys.h"
#include "inputmethod.h"
#include "clipboard.h"
#include "cliphistory.h"
#include "clippopup.h"
#include "netinfo.h"
#include "evqueue.h"
#include "hotkeys.h"
#include "poll.h"
#include "pointer.h"
#include "trackpad.h"
#include "hidinput.h"
#include "monocypher.h"         /* crypto_wipe */
#include "icons.h"
#include "appicon.h"
#include "perm.h"
#include "pkg.h"
#include "proc.h"
#include "shell.h"
#include "users.h"
#include "gui_session.h"
#include "showfile.h"
#include "dnd.h"
#include "winswitch.h"
#include "privsign.h"
#include "sharectl.h"
#include "discovered.h"
#include "handoff_server.h"
#include "filepick_server.h"
#include "keyask_server.h"
#include "display.h"
#include "composer.h"
#include "compose_abi.h"
#include "winlayers.h"
#include "splash.h"
#include "screen_size.h"
#include "page.h"
#include "instances.h"
#include "media_gui.h"
#include "sound_gui.h"
#include "wifi_gui.h"
#include "bt_gui.h"
#include "battery_gui.h"
#include "rowspan.h"
#include "screencopy.h"
#include "winanim.h"
#include "ending.h"
#include "appmenu.h"
#include "cursor.h"
#include "cursor_art.h"
#include "barmenu.h"
#include "dock.h"
#include "dockview.h"
#include "trashcount.h"
#include "hotkeys.h"
#include "fullscreen.h"
#include "frameshown.h"
#include "gpuwin.h"
#include "gpu.h"
#ifdef C3_TESTS
#include "frame_test.h"
#endif
#include "c3os_syscall.h"      /* C3_E* */
#include <string.h>
#include "pathbuf.h"
#include "schedstat.h"     /* trace_event() */

/* The screen size is the display's, read once when the display server starts. GUI_W and GUI_H given at
 * build time are only the size asked for where the display lets us choose (QEMU ramfb). Two sizes from here
 * on (docs/graphics/ui-scale.md, "Where the server is logical and where real"):
 *   screen_w, screen_h   real pixels: the scene, damage, what is presented, the pointer, window buffers
 *   GUI_W, GUI_H         logical pixels: window places, layout and hit tests
 * They are the same at 100 %. PX() turns a logical edge into a real one; gfx draws logical coordinates into
 * the scene, which has the interface size set. */
static int screen_w, screen_h;
static int ui_pct = 100;                /* the interface size in effect */
static int log_w, log_h;                /* the screen in logical pixels */
#undef GUI_W
#undef GUI_H
#define GUI_W log_w
#define GUI_H log_h

static inline int PX(int v) { return ui_pct == 100 ? v : gfx_px(v, ui_pct); }
static inline int UNPX(int p) { return ui_pct == 100 ? p : gfx_unpx(p, ui_pct); }
/* The real rectangle that covers a logical one: outwards, and to the screen's edge where the logical one
 * reaches it (the real screen can be one pixel larger) */
static struct display_rect real_of(int x, int y, int w, int h)
{
    struct display_rect r = { x, y, x + w, y + h };
    if (ui_pct == 100) return r;
    r = (struct display_rect){ gfx_px_floor(x, ui_pct), gfx_px_floor(y, ui_pct), gfx_px_ceil(x + w, ui_pct),
                               gfx_px_ceil(y + h, ui_pct) };
    if (x + w >= log_w) r.x1 = screen_w;
    if (y + h >= log_h) r.y1 = screen_h;
    return r;
}
static struct display_rect real_rect(struct display_rect r)
{
    if (r.x1 <= r.x0 || r.y1 <= r.y0) return (struct display_rect){ 0, 0, 0, 0 };
    return real_of(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
}

#define TITLE_H   UI_TITLE_H
#define PANEL_H   UI_BAR_H
#define RADIUS    UI_WIN_RADIUS
#define POLL_MS   8             /* a device without an interrupt is read this often; else the loop sleeps (loop_wait) */
#define FRAME_US  16000         /* and the screen is redrawn at most this often (62 frames per second) */

bool win_opts_valid(const struct win_opts *o);
/* Pixels of a window: whole pages that the owning process maps (proc/sys_c3.c) */
void *win_px_alloc(size_t bytes);
void *win_px_try_alloc(size_t bytes);       /* without making a cache give pages up */
void  win_px_free(void *px, size_t bytes);
bool  win_px_ref(void *px, size_t bytes);

/* ---- theme ---- */
static bool dark;
static uint32_t accent;
static bool theme_known, theme_dark;        /* what the windows were last told (WIN_EV_THEME) */
static uint32_t theme_accent;
static int accent_idx;          /* setting ui.accent */
#define PAL(n)        (dark ? UI_DARK_##n : UI_LIGHT_##n)       /* include/uitheme.h */
#define ONC           PAL(ON_COLOR)                           /* text on accent colors and colored blocks */
#define DS(n)         (dark ? UI_DS_DARK_##n : UI_DS_LIGHT_##n) /* design system colors (docs/ui/design-system.md) */

/* The chosen accent as a thin line (border of the active window): the accent itself in the dark theme, its
 * text variant in the light theme, where the pastel fill would not show against the background. */
static uint32_t accent_line(void)
{
    static const uint32_t light[] = { UI_DS_LIGHT_TEXT_PINK, UI_DS_LIGHT_TEXT_BLUE, UI_DS_LIGHT_TEXT_TEAL, UI_DS_LIGHT_TEXT_GREEN,
                                      UI_DS_LIGHT_TEXT_YELLOW, UI_DS_LIGHT_TEXT_RED, UI_DS_LIGHT_DIM };
    if (dark || accent_idx < 0 || accent_idx >= (int)(sizeof(light) / sizeof(light[0]))) return 0xFF000000u | accent;
    return light[accent_idx];
}
uint32_t gui_accent_line(void) { return accent_line(); }
#define COL_TEXT      PAL(TEXT)

struct win {
    /* Every window, oldest first, so that ids rise along it: the only list there is, as long as the windows
     * are (docs/graphics/gui.md, "How many windows"). A closed window stays in it, not `used`, until the server loop
     * frees it (reap_dead), so whoever walks the list may close windows on the way. */
    struct win *next, *prev;
    struct win *hnext;              /* the bucket of by_id() */
    bool used;
    bool chip;                      /* an entry of its app in the dock: has_chip(), kept by chips_update() */
    bool system_floor;              /* its memory may go down to the system's reserve (memory_for) */
    bool hidden;                    /* draw_from(): covered in the rectangle being drawn */
    int id;
    char title[48];
    int x, y, w, h;                 /* outer position; client size w x h below the title bar */
    uint32_t *px;
    struct gfx_surface surf;
    int owner;
    uint32_t owner_serial;
    char app[INST_APP_MAX];         /* the program that owns it (proc.app_id), empty for a kernel task */
    char doc[VPATH_MAX];            /* win_set_document: the file it shows, or empty */
    int uid;
    uint8_t cursor;                 /* win_set_cursor: the pointer's shape over the client area */
    int over;                       /* win_set_over: the window this one is a question of, 0: none */
    bool guest;                     /* win_set_over_guest: `over` is a window of the program that started this one */
    int helper_of;                  /* its program may put a window over this one (proc.over_win), 0: none */
    struct evq evq;                 /* events waiting for the app (evqueue.h: moves merge, keys and buttons are kept) */
    sem_t sem;                      /* posted once per win_wait waiter for every queued event and by destroy() */
    /* The tasks sleeping on sem in win_wait (id 0: free entry). A slot with a live waiter is not given to a
     * new window. The entry of a task that was killed while asleep stays behind; task_alive() tells. */
    struct { int id; uint32_t serial; bool any; } waiter[WIN_MAX_WAITERS];     /* any: in win_wait_any */
    bool closing;
    bool no_idle_lock;              /* session_idle_inhibit() */
    uint32_t close_since;
    char hold[WIN_HOLD_MAX];        /* win_hold_close */
    bool asked;                     /* asked to close because the session or the system is ending */
    bool minimized, maxed, resizable;
    bool full;                      /* full screen: no frame, the client area is the screen */
    bool full_maxed;                /* what it was before: maximized, */
    bool restore_due;               /* no memory for its old size yet (fullscreen_leave) */
    int full_x, full_y, full_w, full_h;     /* or at this place with this client size */
    struct fs_press press;          /* the last real key press or click it got */
    uint32_t save_press;            /* press.ms of the one that already let a password save be asked */
    int rx, ry, rw, rh;             /* position and client size to restore after maximizing */
    uint32_t *old_px;               /* pixels before a resize, freed when the owner has fetched the new ones */
    size_t old_bytes;
    /* What the screen shows between a resize and the app's first frame at the new size: what it showed
     * before, cut or filled with the background colour to the new size. NULL: show the window's pixels. */
    uint32_t *stand;
    struct gfx_surface stand_surf;
    uint32_t stand_until;           /* ticks in ms: an app that has drawn nothing by then is not waited for */
    uint8_t text_mode;              /* WIN_TEXT_*: what has the keyboard focus inside the window */
    bool trusted;                   /* win_set_trusted: injected input never reaches it; stays above ordinary windows */
    bool recording;                 /* win_set_recording: hidden, and the bar has its "Stop recording" cell */
    uint32_t recording_since;       /* ms */
    uint32_t flags;                 /* WIN_F_* given to win_create_ex */
    int tabs_w, tabs_w_next;        /* WIN_F_TITLE_TABS: the strip's width, and from the next present (win_set_tabs_width) */
    int min_w, min_h;               /* smallest client size the user may drag it to (win_set_min_size) */
    int open_w, open_h;             /* client size asked for, until the first present (fit_opened) */
    struct appmenu menu;            /* declared by the app (win_set_menus, appmenu.h) */
    uint32_t menu_hash, menu_len;   /* of the last win_set_menus spec: apps send it every frame, it rarely changes */
    bool menu_set;
    bool pointed;                   /* was told the pointer is over its client area (WIN_EV_MOUSE_LEAVE is owed) */
    bool theme_owed;                /* the theme changed and the window was not told yet (WIN_EV_THEME) */
    /* win_views_watch: the owner is told of changes to the window list while the application still may see it */
    bool watches, list_owed;
    int watch_ref;
    char watch_app[INST_APP_MAX];
    uint32_t list_hash;             /* of the list the window was last told about (or answered) */
    /* win_set_no_capture: asked for; or taken back, and holding until a present after `lifted_at`. win_present
     * writes neither, so it cannot undo a mark that is being set. */
    bool no_capture, lifting, marked_once;
    bool back_secret;               /* the back buffer may hold what a mark hid: back_scrub() */
    uint32_t lifted_at;
    uint32_t presents;              /* counts win_present: a picture is made anew only after one */
    uint64_t focused_at;            /* when it, or a question over it, last got the keyboard: a count, 0 never */
    /* win_picture: the last picture, freed with the window and as soon as it may not be given */
    uint32_t *thumb;
    int thumb_w, thumb_h;
    uint32_t thumb_at, thumb_presents;
    volatile bool pdirty;           /* win_present: this part of the client area changed (client coordinates) */
    int px0, py0, px1, py1;
    struct frame_req fr;            /* win_request_frame(): the section "frame answers" */
    /* The optional second buffer (the section "second buffer"): the app draws into it, px is what is shown */
    uint32_t *back;                 /* NULL: none. Of the window's size */
    uint32_t gen;                   /* of the buffers: a new one with every resize and every added buffer */
    const void *dropped;            /* the back buffer last given up: what a process may still have mapped of it */
    bool flip_due;                  /* the app presented 'back': swap at the next collect_presents() */
    bool back_taken;                /* the app was handed 'back' since the last swap: only then may one be asked */
    struct gpuwin gpu;              /* the picture on top of px that the GPU drew (the section "GPU picture") */
};

/* Windows are whole pages of their own, made when one is opened. `order` holds the ids back to front, the
 * minimised ones included, and grows with them; by_id() finds one in a hash. Who changes the hash does it with
 * interrupts off: win_present() reads it without the lock. */
static struct win *wins_first, *wins_last;
#define WIN_BUCKETS 256
static struct win *buckets[WIN_BUCKETS];
#define ORDER_FIRST 64          /* most desktops never need more: no page is taken or kept for `order` */
static int order_first[ORDER_FIRST];
static int *order = order_first, norder, order_cap = ORDER_FIRST;
/* The open windows of every task, for /proc */
static struct { uint32_t serial; int count; } task_windows[MAX_TASKS];
/* Every open window, oldest first. The body may close any window. */
#define for_each_win(w) for (struct win *w = wins_first; w; w = w->next) if (!w->used) {} else
static int focus_id = -1;
/* The paste the user just made (the section "clipboard" below): the window, -1 none, the clipboard's content
 * then, and when */
#define PASTE_MS    1000
static struct { int win; uint32_t serial, ms; } pasted = { .win = -1 };
/* Ends the paste at once: it does not come back when what ended it is gone again */
static void paste_end(void) { pasted.win = -1; }
/* The full screen window (at most one: it has the focus) or -1, what lies over it and whether its app has
 * hidden the pointer (the section "full screen" below) */
static int full_id = -1;
static bool hint_on, pointer_hidden;
static int lock_id = -1;                /* the window the pointer is locked to (win_set_pointer_lock), or -1 */
static bool full_foreign;               /* its app is not of the system image */
static uint32_t hint_until;
static uint32_t real_input_ms, real_move_ms;    /* the last key press, click or move of the user's; the last move */
static uint32_t real_press_ms;                  /* the last key or button press of the user's */
static uint32_t restore_tried_ms;       /* when a size that could not be restored was last tried */
static void fullscreen_clear(void);
static void fullscreen_leave(void);
static void pointer_lock_end(void);
static struct win *win_at(int x, int y);
static bool pointer_set(int x, int y);
static void pointer_move(void);
static struct win *base_of(struct win *w);
static bool has_over(int id);
static struct inst_table instances;     /* one instance per app: what is starting or has files waiting */
static void instance_shown(struct inst *e, struct win *w);
static void frame_answer(struct win *w, uint8_t answer, uint64_t when_us);
static void back_drop(struct win *w);
static uint32_t now_ms(void) { return (uint32_t)(platform_time_us() / 1000); }
static bool has_chip(const struct win *w);
static void watch_inherit(struct win *win);
static struct rmutex lock = RMUTEX_INIT;     /* from boot: win_* calls come before, and without, a display */
/* window transitions (the section of that name, below damage) */
static void transition_open(struct win *w);
static void transition_close(struct win *w);
static void transition_minimize(struct win *w);
static bool has_over(int id);
static void transition_restore(struct win *w);
static bool may_transition(const struct win *w);
static struct winanim_pic picture_of(struct win *w);
static void transition_resize(struct win *w, enum anim_kind kind, struct anim_pose before, struct winanim_pic pic);
static struct anim_pose frame_pose(const struct win *w);
static bool trusted_shown(void);
static bool system_prompt(void);
static bool screen_covered(void);
static struct display_rect work_area(bool maximising);
static bool on_dock(int x, int y);
static void damage(int x, int y, int w, int h);
static void damage_in_win(const struct win *w, int x, int y, int ww, int hh);
static void damage_win(const struct win *w);
static void focus_bar_damage(void);
static void tabs_apply(struct win *w);
static bool rect_clip(struct display_rect *r, struct display_rect c);
static struct display_rect rect_union(struct display_rect a, struct display_rect b);
static void transition_stop(int id);
static void transition_end_all(void);
static volatile bool scene_dirty = true, ready;
#ifdef C3_TESTS
static volatile bool test_lock_after_frame;
#endif
static struct gfx_surface scene;
static const struct display *disp;      /* the screen: pixels reach it only through disp->present() */
static int mx, my, mbuttons;            /* the pointer in logical pixels, for hit tests */
static int rmx, rmy;                    /* and where it is on the screen, in real ones */
/* Mouse settings (pointer.h, docs/ui/pointer.md). Everything they do happens here, before an event reaches a
 * window, so apps need no code for them and a change takes effect with the next event. */
static struct ptr_config pcfg = { .speed = PTR_SPEED_DEF, .scroll_speed = PTR_SPEED_DEF, .double_ms = PTR_DOUBLE_DEF, .accel = PTR_ACCEL_DEF };
static struct ptr_state pstate;
static int rel_x, rel_y;                /* relative motion since the last EV_SYN, in device counts */
static bool rel_pending, rel_seen;      /* rel_seen: a relative pointer has moved since boot (win_pointer_info) */
/* Trackpads (trackpad.h, docs/ui/pointer.md) */
static struct { int speed; bool natural, tap; } tcfg = { TRACKPAD_SPEED_DEF, true, true };
static struct ptr_state tpstate;        /* only how fast the finger moves */
static int64_t tprem[2];
static struct trackpad_scroller scroller;

static void pointer_settings_load(void)
{
    pcfg.speed = setting_get_int(PTR_KEY_SPEED, PTR_SPEED_DEF);
    pcfg.accel = setting_get_int(PTR_KEY_ACCEL, PTR_ACCEL_DEF) != 0;
    pcfg.scroll_speed = setting_get_int(PTR_KEY_SCROLL_SPEED, PTR_SPEED_DEF);
    pcfg.double_ms = setting_get_int(PTR_KEY_DOUBLE_MS, PTR_DOUBLE_DEF);
    pcfg.natural = setting_get_int(PTR_KEY_NATURAL, 0) != 0;
    pcfg.swap = setting_get_int(PTR_KEY_SWAP, 0) != 0;
    ptr_config_clamp(&pcfg);            /* whatever the file says, the pointer stays usable */
    hidinput_set_fn_keys(setting_get_int("keyboard.fn_keys", 0) != 0);
    tcfg.speed = setting_get_int(TRACKPAD_KEY_SPEED, TRACKPAD_SPEED_DEF);
    tcfg.natural = setting_get_int(TRACKPAD_KEY_NATURAL, 1) != 0;
    tcfg.tap = setting_get_int(TRACKPAD_KEY_TAP, 1) != 0;
}

int win_pointer_info(int id)
{
    (void)id;
    return (rel_seen ? WIN_PTR_RELATIVE : 0) | (hidinput_trackpads() ? WIN_PTR_TRACKPAD : 0)
         | (hidinput_apple_keyboards() ? WIN_PTR_APPLE_KEYBOARD : 0);
}
static int drag_id = -1, drag_dx, drag_dy, grab_id = -1;
static int mid_id = -1;             /* the window that got the press of the middle button and is owed its release */
static bool mid_injected;            /* that press came from win_inject() */
static bool grab_injected;          /* the press that made grab_id came from win_inject() */
/* A program that was just started and has no window yet: the pointer says that it is coming */
#define LAUNCH_SHOW_MS 5000u        /* at most this long, for a program that opens none */
static struct { int pid; uint32_t at; } launching;
/* The press the next window grows out of (transition_open): real pixels. ms 0: none, or a key came since */
static struct { int x, y; uint32_t ms; } click;
#define CLICK_OPENS_MS  5000u
/* The dock's icon of the app that is starting (docs/ui/dock.md). app empty: none. stop: when it may end, 0 until
 * a window of the app is there; it always runs whole pushes. */
static struct { char app[INST_APP_MAX]; int pid; uint64_t t0, stop; } push;
#define PUSH_MAX_US   8000000u                /* a program that never opens a window */
static void launch_started(int pid, const char *app);
static void push_end(void);
static int launch(const char *line, bool delivering);
static int drag_x0, drag_y0;        /* where the dragged window was when the drag began */
static bool drag_moves;             /* the pointer has left the place of the press (ptr_dragged): the window or the edge follows it */
static bool grab_left;              /* the left button went down in window grab_id and is still held */
/* A window being resized with the mouse: which edges follow the pointer, where the drag began and what the
 * window was then, and the client size the pointer asks for now */
enum { EDGE_L = 1, EDGE_R = 2, EDGE_T = 4, EDGE_B = 8 };
static struct { int id, edges, button, mx, my, x, y, w, h, want_w, want_h; } rs = { .id = -1 };    /* button: it ends the drag */
static int next_id = 1;

#define WIN_F_KNOWN (WIN_F_FRAMELESS | WIN_F_NO_CHIP | WIN_F_NO_FOCUS | WIN_F_POPUP | WIN_F_BOTTOM | WIN_F_OVERLAY | WIN_F_COVER | \
                     WIN_F_FLOATING | WIN_F_TITLE_TABS | WIN_F_REAL_PIXELS)
/* There is no limit on the number of windows but memory: one app's windows, their pixels included, may take
 * this share of RAM, and none are made from the reserve the pool keeps (memory_for) */
#define WIN_BUDGET_DIVISOR 4
#define WIN_MIN_W   80              /* smallest client size, pixels */
#define WIN_MIN_H   40
#define WIN_FRAMELESS_MIN_H 24      /* a frameless window made at least this high stays that low (a tool bar) */
/* The smallest size the mouse resizes to unless the app says otherwise (or the size it was created with, if
 * that is smaller) */
#define RESIZE_MIN_W 240
#define RESIZE_MIN_H 160
#define GRIP_OUT     6              /* the invisible grab area of an edge: this far outside the frame ... */
#define GRIP_IN      3              /* ... and this far inside it */
#define GRIP_CORNER  14             /* this close to a corner both edges are taken */
_Static_assert(sizeof(struct win_opts) >= WIN_OPTS_MIN && sizeof(struct win_opts) <= WIN_OPTS_MAX, "struct win_opts");

/* Height of the title bar: a frameless window has none */
static int title_h(const struct win *w) { return (w->flags & WIN_F_FRAMELESS) || w->full ? 0 : TITLE_H; }
/* The window under all others (WIN_F_BOTTOM). It is always order[0] and is never raised. */
static bool is_bottom(const struct win *w) { return (w->flags & WIN_F_BOTTOM) != 0; }
/* A box of the system over the desktop for a moment, such as quick search (WIN_F_OVERLAY) */
static bool is_overlay(const struct win *w) { return (w->flags & WIN_F_OVERLAY) != 0; }
#define OVERLAY_MIN_H 20            /* an overlay that is one text field is lower than WIN_MIN_H */
static int min_client_h(const struct win *w) { return is_overlay(w) ? OVERLAY_MIN_H : WIN_MIN_H; }
static int top_h(const struct win *w);
/* A window with tabs in its title bar (WIN_F_TITLE_TABS, docs/graphics/gui.md): its pixels begin at the top of the frame.
 * The system draws the bar, and from those pixels only a strip of the bar: TITLE_H rows, from TABS_X, as wide as
 * the app asked but never over the last TABS_FREE columns. Only there does the app get input in the bar; all
 * else moves the window. In full screen there is no bar and the flag does nothing. */
#define TABS_X    64
#define TABS_FREE 48
static bool tabbed(const struct win *w) { return (w->flags & WIN_F_TITLE_TABS) && title_h(w); }
static int strip_w(const struct win *w)
{
    int max = w->w - TABS_X - TABS_FREE;
    return !tabbed(w) || max < 0 ? 0 : w->tabs_w < max ? w->tabs_w : max;
}
static bool in_strip(const struct win *w, int x, int y)
{
    return x >= w->x + TABS_X && x < w->x + TABS_X + strip_w(w) && y >= w->y && y < w->y + TITLE_H;
}
/* Is (x, y), a point of the window, the app's: below the frame's bar, or in its strip? */
static bool in_client(const struct win *w, int x, int y)
{
    return tabbed(w) ? y >= w->y + TITLE_H || in_strip(w, x, y) : y >= w->y + top_h(w);
}
static bool has_chip(const struct win *w);

bool win_available(void) { return ready; }

/* ---- what the display server sleeps on ----
 * Its loop blocks until gui_wake() or until the next thing it has to do by itself (loop_wait()). Whoever changes
 * something the loop looks at, from another task or an interrupt, calls gui_wake() after the change. The flag
 * keeps at most one post waiting; the loop clears it before it looks, so no change is missed. */
static sem_t wake_sem;
static bool wake_posted;
static volatile bool present_waiting;   /* an app presented something collect_presents() has not taken yet */

void gui_wake(void)
{
    irq_state_t f = arch_irq_save();
    if (ready && !wake_posted) { wake_posted = true; sem_post(&wake_sem); }
    arch_irq_restore(f);
}

/* The task in which the display server runs, once it is up. Recorded by the server itself. */
static int server_id = -1;
static uint32_t server_serial;
bool win_server_task(int *id, uint32_t *serial)
{
    if (!ready || server_id < 0 || !task_alive(server_id, server_serial)) return false;
    *id = server_id;
    *serial = server_serial;
    return true;
}
/* Without a display (or before it is set up) the size that would be asked for, so callers never see 0 */
void win_screen_size(int *w, int *h)
{
    *w = log_w ? log_w : SCREEN_WANT_W;
    *h = log_h ? log_h : SCREEN_WANT_H;
}
void win_screen_pixels(int *w, int *h)
{
    *w = screen_w ? screen_w : SCREEN_WANT_W;
    *h = screen_h ? screen_h : SCREEN_WANT_H;
}

static struct win *by_id(int id)
{
    struct win *w = buckets[(unsigned)id % WIN_BUCKETS];
    while (w && w->id != id) w = w->hnext;
    return w;
}

/* Room in `order` for one more window */
static bool order_reserve(void)
{
    if (norder < order_cap) return true;
    int cap = order_cap < (int)(PAGE_SIZE / sizeof(order[0])) ? (int)(PAGE_SIZE / sizeof(order[0])) : order_cap * 2;
    int *p = win_px_alloc((size_t)cap * sizeof(order[0]));
    if (!p) return false;
    memcpy(p, order, (size_t)norder * sizeof(order[0]));
    if (order != order_first) win_px_free(order, (size_t)order_cap * sizeof(order[0]));
    order = p;
    order_cap = cap;
    return true;
}

/* A new window, filled in: into the list and the hash, and counted for its task. `order` is the caller's. */
static void win_link(struct win *w)
{
    w->prev = wins_last;
    if (wins_last) wins_last->next = w;
    else wins_first = w;
    wins_last = w;
    irq_state_t f = arch_irq_save();
    w->hnext = buckets[(unsigned)w->id % WIN_BUCKETS];
    buckets[(unsigned)w->id % WIN_BUCKETS] = w;
    if (task_windows[w->owner].serial != w->owner_serial) {
        task_windows[w->owner].serial = w->owner_serial;
        task_windows[w->owner].count = 0;
    }
    task_windows[w->owner].count++;
    arch_irq_restore(f);
}

/* No longer findable by its id or counted: the first half of destroy() */
static void win_unhash(struct win *w)
{
    irq_state_t f = arch_irq_save();
    struct win **at = &buckets[(unsigned)w->id % WIN_BUCKETS];
    while (*at && *at != w) at = &(*at)->hnext;
    if (*at) *at = w->hnext;
    if (task_windows[w->owner].serial == w->owner_serial) task_windows[w->owner].count--;
    arch_irq_restore(f);
}

int win_count_of(int task, uint32_t serial)
{
    if (task < 0 || task >= MAX_TASKS || task_windows[task].serial != serial) return 0;
    return task_windows[task].count;
}

static void order_remove(int id)
{
    int j = 0;
    for (int i = 0; i < norder; i++) if (order[i] != id) order[j++] = order[i];
    norder = j;
}

/* Is w a question of the system, or a question over one (win_set_over)? */
static bool stays_above(const struct win *w)
{
    const struct win *base = w->over ? by_id(w->over) : NULL;
    return w->trusted || (base && base->trusted);
}

/* Trusted windows stay above ordinary ones: every ordinary window that was put above one sinks below them all,
 * whether it was raised alone or with others (a window and its questions). The order within each of the two
 * bands is kept. The callers mark the screen for a redraw (scene_dirty). */
static void order_sink(void)
{
    int above = -1;                 /* where the windows that stay above begin so far */
    for (int i = 0; i < norder; i++) {
        const struct win *w = by_id(order[i]);
        if (w && stays_above(w)) { if (above < 0) above = i; }
        else if (above >= 0) {
            int id = order[i];
            memmove(&order[above + 1], &order[above], (size_t)(i - above) * sizeof(order[0]));
            order[above++] = id;
        }
    }
}

/* The event being handled came from win_inject(): set only by inject_drain(). push_event() then marks the
 * events that input produces or causes; never WIN_EV_RESIZE or any other event that is not about input. */
static bool input_injected;
#define INJ_MARKED (1u << WIN_EV_CHAR | 1u << WIN_EV_KEY | 1u << WIN_EV_MOUSE_MOVE | 1u << WIN_EV_MOUSE_DOWN | \
                    1u << WIN_EV_MOUSE_UP | 1u << WIN_EV_SCROLL | 1u << WIN_EV_FOCUS | 1u << WIN_EV_CLOSE | 1u << WIN_EV_MENU | \
                    1u << WIN_EV_MOVE)

static bool waiter_live(const struct win *w, int i) { return task_alive(w->waiter[i].id, w->waiter[i].serial); }

/* A task in win_wait_any sleeps on a semaphore of its own, not on a window's: any_wake[its task id]. It
 * gets one post, whichever of its windows has something first (any_posted). Both are reset under the lock
 * before the task enters a waiter list, so nothing left from an earlier wait, or from a killed task that
 * had the same id, wakes it. Static, so that a post can never reach freed memory. */
static sem_t any_wake[MAX_TASKS];
static bool any_posted[MAX_TASKS];

/* One wake-up for every task sleeping on the window. One for each, not one for all: a task that was woken
 * can be killed before it runs, and its wake-up would be the only one. Call with the lock held. */
static void wake_waiters(struct win *w)
{
    poll_notify(w);                 /* the key of win_pending() */
    for (int i = 0; i < WIN_MAX_WAITERS; i++) {
        if (!waiter_live(w, i)) continue;
        int t = w->waiter[i].id;
        if (!w->waiter[i].any) sem_post(&w->sem);
        else if (!any_posted[t]) { any_posted[t] = true; sem_post(&any_wake[t]); }
    }
}

/* Input counters since boot, shown by the `inputstat` command */
static struct { uint32_t merged, dropped_moves, evicted_moves, lost, max_depth, key_nofocus, budget_out; bool lost_logged; } istat;

/* Queue an event for a window's app. Never blocks the display server; what happens when the app is slow is
 * decided in evqueue.c: pointer moves merge, keys and buttons keep their place. */
static uint64_t input_us;              /* while handle() runs: when the device delivered the event, else 0 */

static void push_event(struct win *w, const struct win_event *in)
{
    struct win_event ev = *in;
    if (!ev.time_us) ev.time_us = input_us ? input_us : platform_time_us();     /* what input caused: its time */
    if (input_injected && ev.type < 32 && (INJ_MARKED >> ev.type & 1)) ev.mods |= WIN_EV_INJECTED;
    switch (evq_push(&w->evq, &ev)) {
    case EVQ_MERGED:       istat.merged++; return;                  /* the app is already due a wake-up for it */
    case EVQ_DROPPED_MOVE: istat.dropped_moves++; return;
    case EVQ_EVICTED_MOVE: istat.evicted_moves++; break;
    case EVQ_LOST:
        istat.lost++;
        if (!istat.lost_logged) { istat.lost_logged = true; kprintf("[gui] window \"%s\": %d key and button events waiting, an event was lost (see inputstat)\n", w->title, EVQ_SIZE); }
        return;
    default: break;
    }
    if (evq_count(&w->evq) > istat.max_depth) istat.max_depth = evq_count(&w->evq);
    wake_waiters(w);
}

/* Raw events handled per turn of the display server loop. The driver's ring holds at most INRING_SIZE and
 * pointer moves take no room in it, so one turn normally empties it; the bound only keeps a turn finite. */
#define INPUT_BUDGET 512

static int held_code = -1;          /* key being auto-repeated (evdev code), see the keyboard section */
static unsigned mods;               /* WIN_MOD_* held right now */

/* Typing latency probe, built only with SOC_CFLAGS=-DINPUT_LATENCY (docs/ui/text-input.md, "Typing latency").
 * One key press at a time is followed from the moment the display server reads it to the end of the
 * composite that shows the app's finished frame; one "[lat]" line per key goes to the console. */
#ifdef INPUT_LATENCY
static struct { int state, npres, ncomp; uint64_t t0, t1, p_first, p_last, c_start, c_end; } lat;
static void lat_finish(void)
{
    /* queue: read by the display server -> taken by the app; first/app: -> the app's first/last finished frame;
     * wait: last frame -> start of the composite that shows it; compose: that composite, including the copy to
     * the screen; ncomp: composites since the first frame; total: key read -> on screen. Microseconds. */
    kprintf("[lat] queue=%u app=%u first=%u wait=%u compose=%u ncomp=%d total=%u\n",
            (unsigned)(lat.t1 - lat.t0), (unsigned)(lat.p_last - lat.t1), (unsigned)(lat.p_first - lat.t1),
            (unsigned)(lat.c_start > lat.p_last ? lat.c_start - lat.p_last : 0), (unsigned)(lat.c_end - lat.c_start),
            lat.ncomp, (unsigned)(lat.c_end - lat.t0));
    lat.state = 0;
}
#endif

static void set_focus(int id)
{
    if (focus_id == id) return;
    /* A question of the system keeps the keyboard until it is gone: no click and no other window takes it, so
     * that nothing can stand in for the question while it is asked. Only another such question can. */
    const struct win *from = by_id(focus_id), *to = by_id(id);
    if (from && stays_above(from) && !(to && stays_above(to))) return;
    if (full_id >= 0 && id != full_id) fullscreen_leave();      /* another window has the keyboard now */
    pointer_lock_end();
    held_code = -1;                                 /* a held key does not repeat into another window */
    paste_end();                                    /* a paste is for the window the user made it in */
    im_reset();
    static uint64_t focus_count;
    struct win *o = by_id(focus_id);
    if (o) push_event(o, &(struct win_event){ .type = WIN_EV_FOCUS, .down = 0 });
    focus_id = id;
    struct win *n = by_id(id);
    sched_focus(n ? n->owner : -1);
    if (n) push_event(n, &(struct win_event){ .type = WIN_EV_FOCUS, .down = 1 });
    if (n) base_of(n)->focused_at = ++focus_count;
    /* what shows the focus: the two frames, the top bar (the app's menus) and the dock (its mark) */
    if (o && !o->minimized) damage_win(o);
    if (n && !n->minimized) damage_win(n);
    focus_bar_damage();
}

/* The window that takes the focus when the focused one goes away: the topmost one that is not minimized.
 * Not the bottom window, which only a click focuses. */
static void focus_topmost(void)
{
    focus_id = -1;
    sched_focus(-1);
    paste_end();                                    /* also when no window takes the focus */
    for (int i = norder - 1; i >= 0; i--) {
        struct win *o = by_id(order[i]);
        if (o && !o->minimized && !is_bottom(o)) { set_focus(o->id); break; }
    }
    if (full_id >= 0 && focus_id != full_id) fullscreen_leave();        /* also when no window takes the focus */
}

/* The window at the bottom of what w stands on, or w itself. Two steps at most: a question of a guest, the
 * guest, and the window under it. */
static struct win *base_of(struct win *w)
{
    for (int n = 0; n < 2 && w->over; n++) {
        struct win *base = by_id(w->over);
        if (!base || is_bottom(base)) break;           /* a question of the desktop is a window of its own */
        w = base;
    }
    return w;
}

/* Call `fn` for every window that stands over `id`, each before those over it: its own questions first, then
 * another program's window (win_set_over_guest), which stays above them because it has the input of this one. */
static void each_over(int id, void (*fn)(struct win *, void *), void *arg)
{
    for (int guest = 0; guest < 2; guest++)
        for_each_win(w) {
            if (w->over != id || w->guest != (guest == 1)) continue;
            fn(w, arg);
            for_each_win(v) if (v->over == w->id) fn(v, arg);
        }
}

/* A dragged window stays where its title bar can be taken again. */
static void keep_reachable(struct win *w)
{
    struct display_rect a = work_area(false);
    if (w->y < a.y0) w->y = a.y0;
    if (w->y > a.y1 - TITLE_H) w->y = a.y1 - TITLE_H;
    if (w->x < a.x0 + 40 - w->w) w->x = a.x0 + 40 - w->w;
    if (w->x > a.x1 - 40) w->x = a.x1 - 40;
}

/* Is another program's window over this one (win_set_over_guest)? Then it takes no input: its client area and its
 * menus get nothing, while its title bar still works, so that it can be moved, minimized and closed. Nothing is
 * stored: it takes input again as soon as that window is gone. */
static bool blocked(const struct win *w)
{
    for_each_win(g) if (g->guest && g->over == w->id) return true;
    return false;
}

static void raise_over(struct win *w, void *top)
{
    if (w->minimized) { transition_restore(w); scene_dirty = true; }
    w->minimized = false;
    damage_win(w);
    order_remove(w->id);
    order[norder++] = *(int *)top = w->id;
}

/* A window and the questions over it go up together, the questions on top and with the focus */
static void raise(int id)
{
    struct win *rw = by_id(id);
    if (rw && is_bottom(rw)) { set_focus(id); return; }     /* focused where it is */
    if (rw) {
        rw = base_of(rw);
        if (rw->minimized) { transition_restore(rw); scene_dirty = true; }
        rw->minimized = false;
        id = rw->id;
    }
    if (!by_id(id)) return;
    damage_win(by_id(id));                  /* what comes up is all that changes: the windows going up */
    order_remove(id);
    order[norder++] = id;
    int top = id;
    each_over(id, raise_over, &top);
    order_sink();
    set_focus(top);
}

/* Bring a window forward, and under it the windows of the same app that have no chip of their own */
static void raise_app(struct win *cw)
{
    for (int i = 0, left = norder; left > 0; left--) {
        struct win *o = by_id(order[i]);
        if (!o || o == cw || !(o->flags & WIN_F_NO_CHIP) || is_bottom(o) || o->owner != cw->owner ||
            o->owner_serial != cw->owner_serial) { i++; continue; }
        if (o->minimized) transition_restore(o);
        o->minimized = false;
        order_remove(o->id);
        order[norder++] = o->id;
    }
    order_sink();
    raise(cw->id);
}

/* May a window be moved to the front, with the keyboard? Not while a trusted window is on screen or would come
 * back with this one (a prompt keeps the keyboard and stays on top), and not while the session is not active. */
static bool may_raise(const struct win *w)
{
    const struct win *base = base_of((struct win *)w);
    for_each_win(o)
        if (o->trusted && (!o->minimized || o == base || o->over == base->id)) return false;
    return session_state() == SESSION_ACTIVE;
}

/* Keep the whole frame on the screen and below the top bar; a frame larger than the screen starts at its
 * top left corner */
static void clamp_pos(struct win *w)
{
    int oh = w->h + top_h(w);
    if (w->x > GUI_W - w->w) w->x = GUI_W - w->w;
    if (w->x < 0) w->x = 0;
    if (w->y > GUI_H - oh) w->y = GUI_H - oh;
    if (w->y < PANEL_H) w->y = PANEL_H;
}

/* Can this version use the options? The size is in range, no flag is unknown, and what lies beyond the
 * fields known here (options of a newer version) is all 0. Also used by the system call layer. */
bool win_opts_valid(const struct win_opts *o)
{
    if (!o || o->size < WIN_OPTS_MIN || o->size > WIN_OPTS_MAX || (o->flags & ~(uint32_t)WIN_F_KNOWN)) return false;
    for (uint32_t i = sizeof(*o); i < o->size; i++)
        if (((const uint8_t *)o)[i]) return false;
    /* tabs are for an app's ordinary window, never for one without a title bar or one of the system's kinds */
    if (o->flags & WIN_F_TITLE_TABS && o->flags & (WIN_F_FRAMELESS | WIN_F_NO_CHIP | WIN_F_POPUP | WIN_F_BOTTOM |
                                                   WIN_F_OVERLAY | WIN_F_COVER | WIN_F_FLOATING)) return false;
    return true;
}

static void destroy(struct win *w);

/* ---- memory of the windows ---- */
/* What a window of this client size takes: its own pages and its pixels */
static uint64_t win_cost(int w, int h) { return PAGE_ALIGN(sizeof(struct win)) + PAGE_ALIGN((uint64_t)w * h * 4); }
/* The pixels of a window's buffer are real ones: its size and scale are in surf (w, h are the logical client) */
static size_t buf_bytes(const struct win *w) { return PAGE_ALIGN((uint64_t)w->surf.w * w->surf.h * 4); }
/* A window's buffer: at the interface size if it was made with WIN_F_REAL_PIXELS, else at 100 % */
static void surf_set(struct gfx_surface *s, uint32_t *px, int w, int h, int scale)
{
    gfx_surface_init(s, px, w, h, w);
    gfx_set_scale(s, scale);
}

/* The windows of one app are counted together, whichever process of it opened them; programs without an app
 * id (parts of the kernel) by their task */
static bool same_app(const struct win *a, const char *app, int owner, uint32_t serial)
{
    return app[0] ? !strcmp(a->app, app) : !a->app[0] && a->owner == owner && a->owner_serial == serial;
}

/* May the app take `more` bytes for windows, giving `less` of its own back? Not beyond its share of RAM, and
 * not out of the reserve: a program of the user's stops at page_reserve_kb(), a program of the system (a
 * question of it among them) at PROC_RESERVE_KB, as for the rest of their memory (proc_spare()). */
static bool memory_for(const char *app, int owner, uint32_t serial, bool system_floor, uint64_t more, uint64_t less)
{
    uint64_t used = 0;
    for_each_win(o) if (same_app(o, app, owner, serial))
        used += win_cost(o->surf.w, o->surf.h) + (o->back ? buf_bytes(o) : 0);
    uint32_t total_kb, free_kb;
    page_stats(&total_kb, &free_kb);
    if (used - less + more > (uint64_t)total_kb * 1024 / WIN_BUDGET_DIVISOR) return false;
    return page_above((system_floor ? PROC_RESERVE_KB : page_reserve_kb()) + (uint32_t)(more / 1024));
}

static void app_name(const char *id, const struct win *w, char *out, size_t cap);

/* A window was refused: the user is told, once until a window has gone again */
static bool refusal_told;
static void window_refused(const char *app, const struct task *me)
{
    if (refusal_told) return;
    refusal_told = true;
    char name[48], body[NOTIFY_BODY_MAX];
    if (app[0]) app_name(app, NULL, name, sizeof(name));
    else strlcpy(name, me->name, sizeof(name));
    ksnprintf(body, sizeof(body), "%s could not open a window. Close some windows and try again.", name);
    notify_system_kind(NOTIFY_ERROR, "Not enough memory", body);
}

/* has_chip() for the windows of one task, after one of them came, went or became trusted. A window created
 * with WIN_F_NO_CHIP still is an entry when it is the oldest window of a program that has no other kind. */
static void chips_update(int owner, uint32_t serial)
{
    const struct win *oldest = NULL;
    bool other = false;
    for_each_win(w) {
        if (w->owner != owner || w->owner_serial != serial) continue;
        if (!oldest) oldest = w;
        if (!(w->flags & WIN_F_NO_CHIP)) other = true;
    }
    for_each_win(w) {
        if (w->owner != owner || w->owner_serial != serial) continue;
        w->chip = !is_bottom(w) && !is_overlay(w) && !w->trusted &&          /* a question is no entry */
                  (!(w->flags & WIN_F_NO_CHIP) || (w == oldest && !other));
    }
}

/* The end of a call from outside that changed something the loop looks at */
static void unlock_and_wake(void)
{
    rmutex_unlock(&lock);
    gui_wake();
}

int win_create_ex(const struct win_opts *opts)
{
    if (!win_opts_valid(opts) || !ready) return -1;
    struct win_opts k;                                      /* our own copy: a caller built with a shorter */
    memset(&k, 0, sizeof(k));                               /* struct gets 0 for the fields it does not have */
    memcpy(&k, opts, opts->size < sizeof(k) ? opts->size : sizeof(k));
    const struct win_opts *o = &k;
    const char *title = o->title;
    int w = o->w, h = o->h;
    int lowest = (o->flags & WIN_F_OVERLAY) ? OVERLAY_MIN_H : WIN_MIN_H;
    if (w < WIN_MIN_W) w = WIN_MIN_W;
    if (h < lowest) h = lowest;
    if (w > GUI_W - 8) w = GUI_W - 8;
    if (h > GUI_H - PANEL_H - TITLE_H - 22 - 6) h = GUI_H - PANEL_H - TITLE_H - 22 - 6;
    if (o->flags & WIN_F_FRAMELESS && o->h >= WIN_FRAMELESS_MIN_H && o->h < h) h = o->h;     /* a thin tool bar */
    if (o->flags & WIN_F_FLOATING && o->w >= WIN_FRAMELESS_MIN_H && o->w < w) w = o->w;      /* a small panel */
    if (o->flags & WIN_F_COVER) { k.flags |= WIN_F_FRAMELESS | WIN_F_NO_CHIP; w = GUI_W; h = GUI_H; }
    rmutex_lock(&lock);
    struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    uint32_t flags = o->flags;
    if (flags & WIN_F_OVERLAY) flags |= WIN_F_FRAMELESS | WIN_F_NO_CHIP;
    if (flags & WIN_F_BOTTOM) {
        for_each_win(b) {
            if (!is_bottom(b)) continue;
            /* one at a time; one left by a program that just ended does not keep its successor out */
            if (task_alive(b->owner, b->owner_serial)) { unlock_and_wake(); return -1; }
            destroy(b);
        }
        flags |= WIN_F_FRAMELESS | WIN_F_NO_CHIP | WIN_F_NO_FOCUS;
        w = GUI_W; h = GUI_H;
    }
    const struct proc *pr = (const struct proc *)me->proc;
    const char *app = pr ? pr->app_id : "";
    bool system_floor = !pr || (pr->is_system && !pr->restrict_level);
    struct win *win = NULL;
    uint32_t *px = NULL;
    int bs = winscale_of_window(flags, ui_pct), bw, bh;
    winscale_client(w, h, bs, &bw, &bh);
    if (memory_for(app, me->id, me->serial, system_floor, win_cost(bw, bh), 0) && order_reserve()) {
        win = win_px_alloc(sizeof(*win));                   /* whole pages, all zero */
        if (win) px = win_px_alloc((size_t)bw * bh * 4);    /* whole pages: the app maps them (proc/sys_c3.c) */
    }
    if (!px) {
        if (win) win_px_free(win, sizeof(*win));
        window_refused(app, me);
        unlock_and_wake();
        return -1;
    }
    win->used = true;
    win->system_floor = system_floor;
    win->id = next_id++;
    strlcpy(win->title, title ? title : "", sizeof(win->title));
    win->flags = flags;
    win->w = w; win->h = h;
    win->open_w = w; win->open_h = h;
    win->min_w = w < RESIZE_MIN_W ? w : RESIZE_MIN_W;
    win->min_h = h < RESIZE_MIN_H ? h : RESIZE_MIN_H;
    gpuwin_init(&win->gpu);
    win->px = px;
    memset(px, 0xFF, (size_t)bw * bh * 4);
    surf_set(&win->surf, px, bw, bh, bs);
    win->owner = me->id;
    win->owner_serial = me->serial;
    if (win->owner == launching.pid) launching.pid = 0;
    if (win->owner == push.pid || (pr && !strcmp(pr->app_id, push.app))) push_end();
    if (pr) {
        strlcpy(win->app, pr->app_id, sizeof(win->app));
        if (pr->is_system && !pr->restrict_level) win->helper_of = pr->over_win;     /* who may, see sys_win_ctl */
    }
    win->uid = me->uid;
    sem_init(&win->sem, 0);
    watch_inherit(win);
    win_link(win);
    chips_update(win->owner, win->owner_serial);
    int n = norder;
    struct display_rect a = work_area(false);
    int th = top_h(win);
    win->x = a.x0 + (a.x1 - a.x0 - w) / 2 + (n % 5) * 28 - 56;
    win->y = a.y0 + (a.y1 - a.y0 - (h + th)) / 2 + (n % 5) * 24 - 48;
    if (win->x + w > a.x1 - 4) win->x = a.x1 - 4 - w;
    if (win->y + h + th > a.y1 - 4) win->y = a.y1 - 4 - h - th;
    if (win->x < a.x0 + 4) win->x = a.x0 + 4;
    if (win->y < a.y0 + 4) win->y = a.y0 + 4;
    if (o->x != WIN_POS_AUTO) win->x = o->x;
    if (o->y != WIN_POS_AUTO) win->y = o->y;
    if (o->x != WIN_POS_AUTO || o->y != WIN_POS_AUTO) clamp_pos(win);
    if (flags & WIN_F_BOTTOM) win->x = win->y = 0;             /* the whole screen: its top rows lie under the bar */
    if (o->flags & WIN_F_COVER) win->x = win->y = 0;
    const struct win *focused = by_id(focus_id);
    /* A new window does not take the keyboard from a trusted one: what is typed into a password dialog must not
     * land in a window that some app opened meanwhile (set_focus refuses that too). */
    bool take_focus = !(flags & WIN_F_NO_FOCUS) && !(focused && stays_above(focused));
    int id = win->id, at = norder;                          /* on top, and focused, unless WIN_F_NO_FOCUS: */
    if (flags & WIN_F_NO_FOCUS && !(flags & WIN_F_FLOATING))    /* then directly below the focused window, if any */
        for (int i = 0; i < norder; i++) if (order[i] == focus_id) at = i;
    while (at > 0 && stays_above(by_id(order[at - 1]))) at--;   /* never above a trusted window (order_sink) */
    if (flags & WIN_F_BOTTOM) at = 0;                       /* under everything, */
    else if (at == 0 && norder && is_bottom(by_id(order[0]))) at = 1;       /* and nothing goes under it */
    for (int i = norder; i > at; i--) order[i] = order[i - 1];
    order[at] = id;
    norder++;
    if (take_focus) set_focus(id);
    transition_open(win);
    struct inst *e = inst_by_task(&instances, me->id, me->serial);
    if (e && !e->windowed) instance_shown(e, win);
    scene_dirty = true;
    unlock_and_wake();
    return id;
}

int win_create(const char *title, int w, int h)
{
    return win_create_ex(&(struct win_opts){ .size = sizeof(struct win_opts), .title = title,
                                              .x = WIN_POS_AUTO, .y = WIN_POS_AUTO, .w = w, .h = h });
}

/* Giving back a window's pixels when the window goes away or is resized. They are given back at once when
 * the owner cannot be using them: an app that runs as a process has the pages mapped and holds its own
 * references; an owner (or a thread of it) that is closing the window itself is done drawing; an owner
 * that has ended draws nothing. Otherwise the owner is an app inside the kernel (the C test apps of
 * gui/app_gtest.c) that may be drawing through the plain
 * pointer win_surface() gave it, while someone else removes or resizes its window: the pages are parked
 * here and given back by reap_dead() when that task has ended. If the list is full they are not given back
 * at all, which costs memory but never lets a task write into pages that already belong to somebody else.
 * Called with the lock held. */
#define MAX_PARKED 8
static struct { void *px; size_t bytes; int owner; uint32_t serial; } parked[MAX_PARKED];

static void px_release(const struct win *w, void *px, size_t bytes)
{
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    bool own = me->id == w->owner && me->serial == w->owner_serial;
    if (tasks[w->owner].proc || own || !task_alive(w->owner, w->owner_serial)) { win_px_free(px, bytes); return; }
    for (int i = 0; i < MAX_PARKED; i++)
        if (!parked[i].px) { parked[i].px = px; parked[i].bytes = bytes; parked[i].owner = w->owner; parked[i].serial = w->owner_serial; return; }
    kprintf("[gui] pixels of a closed window are kept: too many parked for kernel apps that still run\n");
}

static void px_unpark(void)
{
    for (int i = 0; i < MAX_PARKED; i++)
        if (parked[i].px && !task_alive(parked[i].owner, parked[i].serial)) { win_px_free(parked[i].px, parked[i].bytes); parked[i].px = NULL; }
}

/* Show the window's own pixels again (from the next frame) */
static void stand_drop(struct win *w)
{
    if (!w->stand) return;
    win_px_free(w->stand, (size_t)w->stand_surf.w * w->stand_surf.h * 4);      /* only the display server has it */
    w->stand = NULL;
}

static void thumb_drop(struct win *w)
{
    if (w->thumb) win_px_free(w->thumb, (size_t)w->thumb_w * w->thumb_h * 4);
    w->thumb = NULL;
}

static void gpu_drop(struct win *w);

static void destroy(struct win *w)
{
    winswitch_window_gone(w->id);           /* while it can still be listed */
    thumb_drop(w);
    dnd_window_gone(w->id);
    filepick_window_gone(w->id);
    keyask_window_gone(w->id);
    transition_close(w);
    if (w->id == full_id) fullscreen_clear();
    if (w->id == lock_id) lock_id = -1;
    order_remove(w->id);
    /* A question of the desktop hands the focus back to it: the user was there when it was asked */
    struct win *asked = w->over ? by_id(w->over) : NULL;
    if (focus_id == w->id && asked && is_bottom(asked)) set_focus(asked->id);
    else if (focus_id == w->id) focus_topmost();
    if (drag_id == w->id) drag_id = -1;
    if (rs.id == w->id) rs.id = -1;
    if (grab_id == w->id) { grab_id = -1; grab_left = false; }
    if (mid_id == w->id) mid_id = -1;
    stand_drop(w);
    for_each_win(g)                                     /* a guest is asked to close with its window */
        if (g->guest && g->over == w->id) {
            g->over = 0;
            g->guest = false;
            push_event(g, &(struct win_event){ .type = WIN_EV_CLOSE });
        }
    px_release(w, w->px, (size_t)w->surf.w * w->surf.h * 4);
    if (w->old_px) px_release(w, w->old_px, w->old_bytes);
    back_drop(w);
    gpu_drop(w);
    evq_wipe(&w->evq);          /* typed keys the app did or did not read do not stay in memory */
    w->used = false;            /* the window itself goes when nobody sleeps on it any more (reap_dead) */
    win_unhash(w);
    chips_update(w->owner, w->owner_serial);
    refusal_told = false;
    if (is_bottom(w)) session_desktop_gone();   /* started again, unless the session is ending */
    wake_waiters(w);            /* so that all see the window is gone */
    scene_dirty = true;
}

/* Ask a window to close: the app gets WIN_EV_CLOSE and answers with win_close. This is the one entry point
 * for every source of a close request, so that a window without a title bar is asked like any other: the
 * close button calls it today, and log out, Task Manager and the bar are to call it when they get such a
 * command (nothing of that is built in this file yet). 'closing' stays set only while the request sits
 * unread in the queue (taking the event clears it), so a second request removes the window only if the app
 * has not read the first one for 2 seconds. Call with the lock held; the window may be gone afterwards. */
static void request_close(struct win *w)
{
    push_event(w, &(struct win_event){ .type = WIN_EV_CLOSE });
    /* 'closing' stays set only while the request sits unread in the queue (win_wait clears it) */
    if (w->closing && platform_time_us() / 1000 - w->close_since > 2000) {
        task_kill_serial(w->owner, w->owner_serial);    /* refused for a system task: only the window goes */
        destroy(w);                                     /* now, also when the kill has to wait */
    } else {
        w->closing = true;
        w->close_since = (uint32_t)(platform_time_us() / 1000);
    }
}

void win_close(int id)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) destroy(w);
    unlock_and_wake();
}

static int surface_of(int id, struct gfx_surface *out, bool ref)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    int r = -1;
    /* ref: the caller will map the pixels. The references are taken here, under the lock, so that destroy()
     * cannot free the pages between handing out their address and the caller referencing them. */
    if (w && (!ref || win_px_ref(w->surf.px, (size_t)w->surf.stride * (size_t)w->surf.h * 4))) {
        *out = w->surf;
        r = 0;
        const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
        if (w->old_px && me->id == w->owner) {      /* the owner now has the buffer of the new size: the old one can go */
            win_px_free(w->old_px, w->old_bytes);
            w->old_px = NULL;
            w->pdirty = false;          /* presented before this: a frame of the old size, not the one waited for */
            gui_wake();                 /* a resize drag waits for this */
        }
    }
    rmutex_unlock(&lock);
    return r;
}

int win_surface(int id, struct gfx_surface *out) { return surface_of(id, out, false); }

int win_client_size(int id, int *w, int *h)
{
    rmutex_lock(&lock);
    const struct win *win = by_id(id);
    if (win) { *w = win->w; *h = win->h; }
    rmutex_unlock(&lock);
    return win ? 0 : -1;
}

int win_ui_scale(void) { return ui_pct; }
int win_surface_ref(int id, struct gfx_surface *out) { return surface_of(id, out, true); }

/* Called from the app's task: only note what changed; the display server collects it for its next frame.
 * Interrupts off instead of the lock, so an app never waits for a frame that is being composed. */
/* This part of the client area changed. Interrupts off. */
static void mark_dirty(struct win *win, int x0, int y0, int x1, int y1)
{
    if (!win->pdirty) { win->px0 = x0; win->py0 = y0; win->px1 = x1; win->py1 = y1; win->pdirty = true; }
    else {
        if (x0 < win->px0) win->px0 = x0;
        if (y0 < win->py0) win->py0 = y0;
        if (x1 > win->px1) win->px1 = x1;
        if (y1 > win->py1) win->py1 = y1;
    }
    present_waiting = true;
}

/* Note what an app presented; false: nothing of it is inside the window. Interrupts off. */
static bool note_present(struct win *win, int x, int y, int w, int h)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = w > win->w - x ? win->w : x + w, y1 = h > win->h - y ? win->h : y + h;
    if (x1 <= x0 || y1 <= y0) return false;
    win->presents++;
    mark_dirty(win, x0, y0, x1, y1);
    return true;
}

static void note_latency(int id)
{
#ifdef INPUT_LATENCY
    if (lat.state == 2 && id == focus_id) { lat.p_last = platform_time_us(); if (!lat.npres++) lat.p_first = lat.p_last; }
#endif
    (void)id;
}

void win_present_rect(int id, int x, int y, int w, int h)
{
    irq_state_t f = arch_irq_save();
    struct win *win = by_id(id);
    /* the back buffer is meant, if the app has it in hand: else there is nothing of its own in there */
    bool wake = false;
    if (win) {
        bool first = !win->pdirty, flip = false;
        if (note_present(win, x, y, w, h)) {
            if (win->back && win->back_taken && !win->flip_due) flip = win->flip_due = true;
            wake = first || flip;
        }
    }
    arch_irq_restore(f);
    trace_event(TR_PRESENT, (uint32_t)id, 0);
    if (wake) gui_wake();
    note_latency(id);
}

int win_request_frame(int id, int x, int y, int w, int h)
{
    int r = -1;
    irq_state_t f = arch_irq_save();        /* one section: the server sees the present and the request together */
    struct win *win = by_id(id);
    if (win && win->fr.state == FR_IDLE && note_present(win, x, y, w, h)) {
        r = fr_ask(&win->fr, now_ms());
        if (win->back && win->back_taken) win->flip_due = true;
    }
    arch_irq_restore(f);
    trace_event(TR_PRESENT, (uint32_t)id, r > 0 ? (uint32_t)r : 0);
    if (r > 0) { gui_wake(); note_latency(id); }
    return r;
}
void win_present(int id) { win_present_rect(id, 0, 0, GUI_W, GUI_H); }

void win_set_title(int id, const char *title)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w && strncmp(w->title, title, sizeof(w->title) - 1)) {
        strlcpy(w->title, title, sizeof(w->title));
        if (!w->minimized) damage_win(w);
        focus_bar_damage();                     /* the title stands in the dock's window list and the switcher */
    }
    unlock_and_wake();
}

#ifdef WIN_WAIT_TEST
volatile uint32_t win_test_wait_gap_ms;     /* test only (SOC_CFLAGS=-DWIN_WAIT_TEST): see win_wait and gtest waitrace */
#endif

/* ---- second buffer (include/win.h, win_buffer_add; docs/graphics/frame-timing.md) ----
 * The server reads px only. The app draws into 'back' and asks for a swap, which collect_presents() makes under
 * the lock, so nothing is read while it is written. 'back' and 'flip_due' change with interrupts masked too:
 * win_flip() and the presents look at them without the lock. */
static void back_drop(struct win *w)
{
    irq_state_t f = arch_irq_save();
    uint32_t *px = w->back;
    w->back = NULL;
    if (px) w->dropped = px;
    /* a swap that will not happen: the old picture stays, so a mark just taken back holds for another present */
    if (w->flip_due && w->lifting) w->lifted_at = w->presents;
    w->flip_due = w->back_taken = false;
    w->gen = w->gen >= 0x7FFFFFFF ? 1 : w->gen + 1;
    arch_irq_restore(f);
    if (px) px_release(w, px, (size_t)w->surf.w * w->surf.h * 4);    /* before a resize changes the size */
}

#ifdef C3_TESTS
static volatile bool test_hold_swaps;
#endif

static bool buffers_swap(struct win *w)         /* interrupts off, lock held; true: they changed places */
{
#ifdef C3_TESTS
    if (test_hold_swaps) return false;
#endif
    if (!w->flip_due) return false;
    w->flip_due = w->back_taken = false;
    if (!w->back) return false;
    uint32_t *shown = w->back;
    w->back = w->px;
    w->px = shown;
    surf_set(&w->surf, shown, w->surf.w, w->surf.h, w->surf.scale);
    return true;
}

/* A window that holds a secret keeps no older picture in its back buffer: whatever brings that buffer to the
 * screen again, it shows nothing the screen does not. After the mark has ended, the first such copy leaves both
 * buffers without the secret, and there are no more. Lock held, so the app cannot be handed it meanwhile. */
static void back_scrub(struct win *w)
{
    if (!w->back_secret || !w->back) return;
    memcpy(w->back, w->px, (size_t)w->surf.w * w->surf.h * 4);
    if (!w->no_capture && !w->lifting) w->back_secret = false;
}

#ifdef C3_TESTS
static bool test_no_buffer;
#endif

static bool may_have_buffer(const struct win *w)
{
#ifdef C3_TESTS
    (void)w;
    return true;            /* gui/frame_gtest.c is a kernel task, and resizes its own windows */
#else
    /* the kernel's own apps draw through plain pointers: a buffer could not be freed under them */
    return tasks[w->owner].proc != NULL;
#endif
}

static int back_surface(int id, struct gfx_surface *out, bool add, bool ref)
{
    int r = WIN_BUF_GONE;
    bool added = false;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    size_t bytes = w ? (size_t)w->surf.w * w->surf.h * 4 : 0;
    if (w && !w->back && add) {
        if (w->old_px) r = WIN_BUF_BUSY;            /* resized, and the app has not fetched the surface */
        else if (may_have_buffer(w) && !gpuwin_any(&w->gpu)) {
            uint32_t *px = memory_for(w->app, w->owner, w->owner_serial, w->system_floor, PAGE_ALIGN(bytes), 0)
                           ? win_px_try_alloc(bytes) : NULL;
#ifdef C3_TESTS
            if (px && test_no_buffer) { win_px_free(px, bytes); px = NULL; }
#endif
            if (!px) r = WIN_BUF_NOMEM;
            else {
                memcpy(px, w->px, bytes);       /* before it is there: a present may look at any time */
                irq_state_t f = arch_irq_save();
                w->back = px;
                w->back_taken = false;
                w->gen = w->gen >= 0x7FFFFFFF ? 1 : w->gen + 1;
                arch_irq_restore(f);
                added = true;
            }
        }
    }
    if (w && w->back) {
        if (w->flip_due) r = WIN_BUF_BUSY;
        else if (ref && !win_px_ref(w->back, bytes)) r = WIN_BUF_GONE;
        else {
            if (add && !added) memcpy(w->back, w->px, bytes);       /* never a buffer that was not drawn */
            surf_set(out, w->back, w->surf.w, w->surf.h, w->surf.scale);
            if (!ref) w->back_taken = true;     /* for a process: once it is mapped (win_back_taken()) */
            r = (int)w->gen;
        }
    }
    rmutex_unlock(&lock);
    return r;
}

void win_back_taken(int id)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w && w->back) w->back_taken = true;
    rmutex_unlock(&lock);
}

void win_buffer_abort(int id)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w && w->back && !w->back_taken && !w->flip_due) back_drop(w);
    rmutex_unlock(&lock);
}

int win_buffer_add(int id, struct gfx_surface *back) { return back_surface(id, back, true, false); }
int win_back(int id, struct gfx_surface *back) { return back_surface(id, back, false, false); }
int win_buffer_add_ref(int id, struct gfx_surface *back) { return back_surface(id, back, true, true); }
int win_back_ref(int id, struct gfx_surface *back) { return back_surface(id, back, false, true); }

void win_buffers(int id, const void **front, const void **back)
{
    rmutex_lock(&lock);
    const struct win *w = by_id(id);
    *front = w ? w->px : NULL;
    *back = w ? w->back : NULL;
    rmutex_unlock(&lock);
}

const void *win_dropped_back(int id)
{
    rmutex_lock(&lock);
    const struct win *w = by_id(id);
    const void *px = w ? w->dropped : NULL;
    rmutex_unlock(&lock);
    return px;
}

int win_flip(int id, int generation, int x, int y, int w, int h)
{
    int r = -1;
    irq_state_t f = arch_irq_save();
    struct win *win = by_id(id);
    if (win && win->fr.state == FR_IDLE) {
        if (!win->back || (uint32_t)generation != win->gen) {
            /* drawn into a buffer that is gone: nothing of it is published, and the answer says so */
            r = fr_ask(&win->fr, now_ms());
            win->fr.drop = true;
        } else if (!win->flip_due && win->back_taken && note_present(win, x, y, w, h)) {
            win->flip_due = true;
            r = fr_ask(&win->fr, now_ms());
        }
    }
    arch_irq_restore(f);
    trace_event(TR_PRESENT, (uint32_t)id, r > 0 ? (uint32_t)r : 0);
    if (r > 0) { gui_wake(); note_latency(id); }
    return r;
}

int win_buffer_drop(int id)
{
    int r = WIN_BUF_GONE;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) {
        if (w->back && (w->flip_due || fr_pending(&w->fr) || w->stand)) r = WIN_BUF_BUSY;
        else { if (w->back) back_drop(w); r = 0; }
    }
    rmutex_unlock(&lock);
    return r;
}

/* ---- GPU picture (include/win.h, win_gpu_attach; gui/gpuwin.h; docs/graphics/gpu-window-buffers.md) ----
 * The composer reads the shown buffer itself (gpu_layers()). Whatever the CPU draws takes the part it needs into the
 * window's own pixels first (gpu_pull()): px under the picture is nobody else's. */
static volatile bool gpu_waiting;       /* a presented picture waits for its fence */

/* The shown picture within r (pixels of the buffer) into px */
static void gpu_pull(const struct win *w, struct display_rect r)
{
    if (gpuwin_front(&w->gpu)) gpuwin_pull(&w->gpu, w->px, w->surf.w, w->surf.h, r);
}
static void gpu_pull_all(const struct win *w) { gpu_pull(w, (struct display_rect){ 0, 0, w->surf.w, w->surf.h }); }

/* Let go of a slot, or of all (-1). A frame that waits in it is never shown: a mark just taken back holds for
 * another present, as in back_drop(). Lock held. */
static void gpu_let_go(struct win *w, int slot)
{
    irq_state_t f = arch_irq_save();
    bool waited = gpuwin_waits(&w->gpu);
    gpuwin_detach(&w->gpu, slot);
    if (waited && !gpuwin_waits(&w->gpu) && w->lifting) w->lifted_at = w->presents;
    arch_irq_restore(f);
}
static void gpu_drop(struct win *w) { gpu_let_go(w, -1); }

void win_gpu_signalled(void)
{
    if (!gpu_waiting) return;
    present_waiting = true;
    gui_wake();
}

int win_gpu_attach(int id, struct gpu_bo *bo, const struct win_gpu_buffer *b)
{
    if (!gpuwin_fits(bo->map_size, b->offset, b->w, b->h, b->stride)) return WIN_BUF_BAD;
    const struct gpuwin_buf buf = { .bo = bo, .offset = b->offset, .w = b->w, .h = b->h, .stride = b->stride / 4 };
    int r = WIN_BUF_GONE;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w && !w->trusted && !w->back && may_have_buffer(w)) {
        irq_state_t f = arch_irq_save();
        r = gpuwin_attach(&w->gpu, &buf);
        arch_irq_restore(f);
        if (r < 0) r = WIN_BUF_BUSY;
    }
    rmutex_unlock(&lock);
    return r;
}

/* As the presents above: in the app's task, and never waiting for a frame that is being composed */
int win_gpu_present(int id, const struct win_gpu_frame *frame, struct gpu_sync *fence)
{
    int r = WIN_BUF_GONE;
    irq_state_t f = arch_irq_save();
    struct win *w = by_id(id);
    if (w && (w->fr.state != FR_IDLE || gpuwin_waits(&w->gpu))) r = WIN_BUF_BUSY;
    else if (w && !gpuwin_may_present(&w->gpu, frame, w->surf.w, w->surf.h)) r = WIN_BUF_BAD;
    else if (w) {
        gpuwin_present(&w->gpu, frame, fence);
        fence = NULL;
        w->presents++;
        r = fr_ask(&w->fr, now_ms());
        present_waiting = gpu_waiting = true;
    }
    arch_irq_restore(f);
    if (fence) gpu_sync_put(fence);
    trace_event(TR_PRESENT, (uint32_t)id, r > 0 ? (uint32_t)r : 0);
    if (r > 0) { gui_wake(); note_latency(id); }
    return r;
}

#ifdef C3_TESTS
void win_test_fail_buffer(bool on) { test_no_buffer = on; }
void win_test_hold_swaps(bool on) { test_hold_swaps = on; }

/* The pixels the server reads, as a whole: true if they are of one colour */
bool win_test_one_colour(int id)
{
    bool one = true;
    rmutex_lock(&lock);
    const struct win *w = by_id(id);
    for (size_t i = 1; w && i < (size_t)w->surf.w * w->surf.h && one; i++) one = w->px[i] == w->px[0];
    rmutex_unlock(&lock);
    return one;
}
#endif

/* The refresh period the display gives, else 60 Hz */
static uint32_t refresh_us(void)
{
    uint32_t mhz = disp ? disp->mode.refresh_mhz : 0;
    return mhz ? 1000000000u / mhz : 16667;
}

/* Something for win_wait to hand out: a queued event or a frame answer */
static bool has_event(const struct win *w) { return !evq_empty(&w->evq) || w->fr.state == FR_DONE; }

/* The next event of a window. A ready frame answer goes first when nothing is queued, and ahead of the queue
 * once enough has gone past it (gui/frameshown.h): steady input cannot hold it back. Lock held. */
static bool next_event(struct win *w, struct win_event *ev)
{
    if (fr_due(&w->fr, evq_empty(&w->evq), now_ms())) {
        fr_take(&w->fr, ev, refresh_us());
        ev->button = ev->mods = w->back && !w->flip_due;    /* free, and it holds the frame before the last */
        return true;
    }
    if (!evq_pop(&w->evq, ev)) return false;
    fr_passed(&w->fr);
    if (ev->type == WIN_EV_CLOSE) w->closing = false;       /* the app took the close request: it is not stuck */
    return true;
}

int win_wait(int id, struct win_event *ev, uint32_t timeout_ms)
{
    /* The lock cannot be held while sleeping, so the window may be destroyed between "nothing queued" and the
     * sleep. A task therefore enters itself in the slot's waiter list before it gives up the lock and leaves
     * it after waking. An event and destroy() post once per entry (an event queued while nobody is entered
     * needs no post: the next call finds it), and a closed window's memory is kept while a live task is in
     * its list (reap_dead), so the semaphore and the entry are still there when this one wakes. */
    for (;;) {
        rmutex_lock(&lock);
        struct win *w = by_id(id);
        if (!w) { rmutex_unlock(&lock); return -1; }
#ifdef INPUT_LATENCY
        if (lat.state == 2 && lat.npres && id == focus_id) {        /* the app has drawn and is back for the next event */
            lat.state = 3;
            if (lat.c_end > lat.p_last) lat_finish();
        }
#endif
        if (next_event(w, ev)) {
#ifdef INPUT_LATENCY
            if (lat.state == 1 && id == focus_id && (ev->type == WIN_EV_CHAR || (ev->type == WIN_EV_KEY && ev->down))) { lat.t1 = platform_time_us(); lat.state = 2; }
#endif
            rmutex_unlock(&lock);
            return 1;
        }
        if (timeout_ms == 0) { rmutex_unlock(&lock); return 0; }    /* a poll: never wait */
        int slot = -1;
        bool others = false;
        for (int i = 0; i < WIN_MAX_WAITERS; i++) {
            if (!waiter_live(w, i)) { if (slot < 0) slot = i; }
            else if (!w->waiter[i].any) others = true;          /* a win_wait_any does not sleep on w->sem */
        }
        if (slot < 0) { rmutex_unlock(&lock); return -1; }     /* too many: never sleep unrecorded */
        /* Nobody sleeps here and the queue is empty: what is left in the semaphore (events that were taken
         * without sleeping, a killed waiter's wake-up) would only make this task look again for nothing */
        if (!others) sem_init(&w->sem, 0);
        w->waiter[slot].id = current_task->id;
        w->waiter[slot].serial = current_task->serial;
        w->waiter[slot].any = false;
        rmutex_unlock(&lock);
#ifdef WIN_WAIT_TEST
        if (win_test_wait_gap_ms) task_sleep(win_test_wait_gap_ms);     /* test only: hold the gap open (gtest waitrace) */
#endif
        bool got = timeout_ms == WAIT_FOREVER ? (sem_wait(&w->sem), true) : sem_wait_timeout(&w->sem, timeout_ms);
        rmutex_lock(&lock);
        w->waiter[slot].id = 0;                         /* still allocated: we were in its list */
        bool there = w->used;
        rmutex_unlock(&lock);
        if (!got) return there ? 0 : -1;                /* timed out: nothing was taken from the semaphore */
    }
}

/* What win_wait_any reports: the first window of the list that is gone, else the first with an event
 * waiting, else -1. Gone comes first so that a close is named even when it gave another window something
 * to read (the focus). Call with the lock held. */
static int first_ready(const int *ids, int n)
{
    int ready = -1;
    for (int i = 0; i < n; i++) {
        struct win *w = by_id(ids[i]);
        if (!w) return i;
        if (ready < 0 && has_event(w)) ready = i;
    }
    return ready;
}

/* Window `id`, a closed one that still has somebody in its list included */
static struct win *by_id_or_closed(int id)
{
    struct win *w = by_id(id);
    for (struct win *c = wins_first; !w && c; c = c->next) if (c->id == id) w = c;
    return w;
}

/* The first free place in the waiter list, -1: none */
static int free_place(const struct win *w)
{
    for (int k = 0; k < WIN_MAX_WAITERS; k++) if (!waiter_live(w, k)) return k;
    return -1;
}

/* win_wait for several windows. It only says which window has something; the event stays in that window's
 * queue for win_wait or win_poll. The task enters itself in the waiter list of every window before it gives
 * up the lock, after having looked at all queues under the same lock, so nothing can arrive unseen; it
 * leaves all of them again before it returns. A task killed while asleep leaves entries behind that are
 * dead by their serial, as with win_wait. */
int win_wait_any(const int *ids, int n, uint32_t timeout_ms)
{
    if (!ids || n < 1 || n > WIN_WAIT_ANY_MAX) return -1;
    for (int i = 0; i < n; i++)
        for (int k = 0; k < i; k++) if (ids[k] == ids[i]) return -1;
    int t = current_task->id;
    for (;;) {
        rmutex_lock(&lock);
        int ready = first_ready(ids, n);
        if (ready >= 0 || timeout_ms == 0) { rmutex_unlock(&lock); return ready >= 0 ? ids[ready] : 0; }
        for (int i = 0; i < n; i++)                         /* a place on every window, or on none */
            if (free_place(by_id(ids[i])) < 0) { rmutex_unlock(&lock); return -1; }
        sem_init(&any_wake[t], 0);
        any_posted[t] = false;
        for (int i = 0; i < n; i++) {
            struct win *w = by_id(ids[i]);                  /* not NULL: it would have been ready */
            int k = free_place(w);
            w->waiter[k].id = t;
            w->waiter[k].serial = current_task->serial;
            w->waiter[k].any = true;
        }
        rmutex_unlock(&lock);
#ifdef WIN_WAIT_TEST
        if (win_test_wait_gap_ms) task_sleep(win_test_wait_gap_ms);
#endif
        bool got = timeout_ms == WAIT_FOREVER ? (sem_wait(&any_wake[t]), true) : sem_wait_timeout(&any_wake[t], timeout_ms);
        rmutex_lock(&lock);
        for (int i = 0; i < n; i++) {
            struct win *w = by_id_or_closed(ids[i]);
            for (int k = 0; w && k < WIN_MAX_WAITERS; k++)
                if (w->waiter[k].id == t && w->waiter[k].any && w->waiter[k].serial == current_task->serial) w->waiter[k].id = 0;
        }
        ready = first_ready(ids, n);
        rmutex_unlock(&lock);
        if (ready >= 0) return ids[ready];
        if (!got) return 0;
    }
}

/* ---- text focus and clipboard ---- */
void win_text_input(int id, int mode)
{
    if (mode == WIN_TEXT_SHORTCUT && !win_caller_is_system()) return;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w && w->text_mode != mode) {
        w->text_mode = (uint8_t)mode;
        if (id == focus_id) im_reset();
    }
    unlock_and_wake();
}

/* The clipboard belongs to the user: only the app whose window has the focus may read or replace it. */
static bool caller_has_focus(void)
{
    struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    rmutex_lock(&lock);
    struct win *w = by_id(focus_id);
    bool ok = w && w->owner == me->id && w->owner_serial == me->serial;
    rmutex_unlock(&lock);
    return ok;
}

/* The calling app instance as a clipboard owner: task id and its serial, never 0 */
static uint64_t caller_clip_owner(void)
{
    struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    return ((uint64_t)(uint32_t)me->id << 32 | (uint32_t)me->serial) + 1;
}

/* A copy also goes into the clipboard history; a secret (below) never does */
int win_clip_set(const char *s, int n)
{
    if (!caller_has_focus() || clip_put(CLIP_TEXT, s, n)) return -1;
    rmutex_lock(&lock);
    if (session_state() == SESSION_ACTIVE && cliph_add(s, n, 0) && clippop_up()) scene_dirty = true;
    unlock_and_wake();
    return 0;
}
int win_clip_set_secret(const char *s, int n, uint32_t ttl_ms)
{
    return caller_has_focus() ? clip_put_owned(CLIP_TEXT, s, n, caller_clip_owner(), ttl_ms, CLIP_SECRET) : -1;
}
/* No focus needed: an app must be able to take its secret back while another window is in front */
int win_clip_clear_own(void) { return clip_clear_owned(caller_clip_owner()) ? 1 : 0; }
int win_clip_get(char *out, int max)
{
    return caller_has_focus() ? clip_read(CLIP_TEXT, out, max) : -1;
}
int win_clip_size(void)
{
    return caller_has_focus() ? clip_size(CLIP_TEXT) : -1;
}
int win_clip_has(void)
{
    return caller_has_focus() ? clip_size(CLIP_TEXT) > 0 : -1;
}

/* ---- paste by the user's own action (docs/security/sandbox-design.md, "Paste") ----
 * Only this file calls it, where it sees for itself that a person pasted: never for what an app says or for
 * injected input. */
static void paste_allow(int id)
{
    pasted.win = id;
    pasted.serial = clip_serial();
    pasted.ms = millis();
}

bool win_clip_pasted(bool use, uint32_t *serial)
{
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    rmutex_lock(&lock);
    if (session_state() != SESSION_ACTIVE || session_shield() || system_prompt()) paste_end();
    const struct win *w = by_id(pasted.win);
    bool ok = w && focus_id == w->id && w->owner == me->id && w->owner_serial == me->serial &&
              millis() - pasted.ms <= PASTE_MS && clip_serial() == pasted.serial;
    if (ok) *serial = pasted.serial;
    if (ok && use) paste_end();                 /* one paste, one read */
    rmutex_unlock(&lock);
    return ok;
}

/* ---- one instance per app (docs/apps/apps.md, "One instance") ----
 * win_launch() is the one launch call of the Start menu, the bar, Files and apps that start apps. For a
 * single-instance app that is already running or starting it hands the argument to that instance instead of
 * starting another. All of it is guarded by `lock`, which is what makes two launches at once safe. */

/* Has the process restricted itself (C3_sbx_restrict)? It can no longer take a launch's argument. */
static bool restricted(int pid, uint32_t serial)
{
    irq_state_t f = arch_irq_save();                /* the process is not released while it is looked at */
    const struct proc *p = task_alive(pid, serial) ? tasks[pid].proc : NULL;
    bool r = p && p->restrict_level;
    arch_irq_restore(f);
    return r;
}

/* The window that stands for the app `app` of user `uid`: its topmost one with a chip, or NULL. With
 * `delivering` an argument, instances that cannot take it are passed over. */
static struct win *instance_window(const char *app, int uid, bool delivering)
{
    for (int i = norder - 1; i >= 0; i--) {
        struct win *w = by_id(order[i]);
        if (w && !w->over && !w->trusted && has_chip(w) && w->uid == uid && !strcmp(w->app, app) &&
            task_alive(w->owner, w->owner_serial) && !(delivering && restricted(w->owner, w->owner_serial)))
            return w;
    }
    return NULL;
}

/* Arguments that will never arrive: say so, the launch call has long returned success */
static void open_lost(const struct inst *e)
{
    char body[NOTIFY_BODY_MAX];
    ksnprintf(body, sizeof(body), "%s did not start: %s", e->app, inst_oldest(e));
    notify_system_kind(NOTIFY_ERROR, "Could not open", body);
}

static void instances_expire(void) { inst_expire(&instances, now_ms(), task_alive, open_lost); }

static void push_open(struct win *w) { push_event(w, &(struct win_event){ .type = WIN_EV_OPEN }); }

/* A starting instance made its first window: tell it what has been waiting */
static void instance_shown(struct inst *e, struct win *w)
{
    e->windowed = true;
    for (int i = 0; i < e->count; i++) push_open(w);
}

/* Raising moves the keyboard: only for what the display server starts itself, or the app that has the focus
 * (as win_raise). The caller is who it is, never what it says. */
static void raise_for_caller(struct win *w)
{
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    const struct win *f = by_id(focus_id);
    bool may = current_task->id == server_id || (f && f->owner == me->id && f->owner_serial == me->serial);
    if (may && may_raise(w)) raise_app(w);
}

/* Hand a launch to the instance that runs (w) or is starting (w == NULL, e set). Returns its pid, or -1 when
 * the argument cannot be delivered. */
_Static_assert(INST_ARG_MAX >= 2 * VPATH_MAX + 64, "an argument and a directory of full length");

static int instance_hand_over(struct win *w, struct inst *e, const char *app, int uid, const char *arg,
                              const char *dir)
{
    if (*arg) {
        if (session_state() != SESSION_ACTIVE) return -1;       /* a locked screen gets no events but its own */
        if (w) {
            if (evq_count(&w->evq) >= EVQ_SIZE - EVQ_RESERVE) return -1;       /* the event must not be lost */
            if (!e) {
                if (!(e = inst_add(&instances, app, uid, now_ms()))) return -1;
                inst_bind(e, w->owner, w->owner_serial);
                e->windowed = true;
            }
        }
        if (inst_queue(e, arg, dir)) return -1;
        if (w) push_open(w);
    }
    if (!w) return e->pid;
    raise_for_caller(w);
    return w->owner;
}

/* The window of the app `app` that shows the file the argument names, or NULL */
static struct win *document_window(const char *app, int uid, const char *arg)
{
    PATH_BUF(word);
    PATH_BUF(path);
    if (!word || !path || inst_first_word(arg, word, VPATH_MAX) <= 0 || vfs_resolve(word, path)) return NULL;
    for_each_win(w) {
        if (!w->trusted && w->uid == uid && !strcmp(w->app, app) && !strcmp(w->doc, path) &&
            task_alive(w->owner, w->owner_serial))
            return w;
    }
    return NULL;
}

/* The app has a window now: its push ends when it is back at rest */
static void push_end(void)
{
    uint64_t t = platform_time_us() - push.t0;
    if (push.app[0] && !push.stop) push.stop = push.t0 + (t / DOCK_PUSH_US + 1) * DOCK_PUSH_US;
}

/* With the lock held, after a program was started: unless it has opened a window already */
static void launch_started(int pid, const char *app)
{
    if (pid <= 0) return;
    if (setting_get_int("ui.animations", 1)) {
        strlcpy(push.app, app, sizeof(push.app));
        push.pid = pid;
        push.t0 = platform_time_us();
        push.stop = 0;
        scene_dirty = true;                     /* an app that is not kept gets its cell now */
    }
    for (int i = 0; i < norder; i++) {
        const struct win *w = by_id(order[i]);
        if (w && w->owner == pid) { push_end(); return; }
    }
    launching.pid = pid;
    launching.at = millis();
}

int win_launch(const char *line)
{
    const char *space = strchr(line, ' ');
    while (space && *space == ' ') space++;
    return launch(line, space && *space);       /* an argument goes only to an instance that can take it */
}

/* delivering: instances that cannot take something are passed over */
static int launch(const char *line, bool delivering)
{
    char name[INST_APP_MAX];
    PATH_BUF(word);
    if (!word) return -1;
    size_t n = strcspn(line, " ");
    bool single = false;
    /* an installed app named by the path of its program is a launch of that app; `line` still runs the path */
    bool package = proc_package_program(line, n, name, &single);
    if (!package) strlcpy(name, line, n < sizeof(name) ? n + 1 : sizeof(name));
    const char *arg = line + n;
    while (*arg == ' ') arg++;
    /* what the display server starts itself (Start menu) runs as the signed-in user */
    bool as_user = current_task->id == server_id;
    if (!package && n >= sizeof(name)) return session_spawn(line, name, as_user, NULL);

    struct user u;
    int uid = as_user && !session_user(&u) ? (int)u.uid : (int)current_task->uid;
    if (!(package ? single : proc_single_instance(name))) {    /* several may run, but one file is not opened twice */
        rmutex_lock(&lock);
        struct win *w = *arg ? document_window(name, uid, arg) : NULL;
        int pid = w ? w->owner : 0;
        if (w) raise_for_caller(w);
        unlock_and_wake();
        if (pid) return pid;
        pid = session_spawn(line, name, as_user, NULL);
        rmutex_lock(&lock);
        launch_started(pid, name);
        unlock_and_wake();
        return pid;
    }

    /* a relative path means the same file to the instance that gets it: send the caller's directory along */
    const char *dir = inst_first_word(arg, word, VPATH_MAX) > 0 && word[0] != '/' ? current_task->cwd : "";
    rmutex_lock(&lock);
    instances_expire();
    struct win *w = instance_window(name, uid, delivering);
    struct inst *e = w ? inst_by_task(&instances, w->owner, w->owner_serial) : inst_starting(&instances, name, uid);
    if (!w && e && e->pid && delivering && restricted(e->pid, e->serial)) {   /* restricted before its first window */
        if (e->count) open_lost(e);
        inst_drop(e);
        e = NULL;
    }
    if (w || e) {
        int pid = instance_hand_over(w, e, name, uid, arg, dir);
        unlock_and_wake();
        return pid;
    }
    e = inst_add(&instances, name, uid, now_ms());       /* NULL (table full): started without being tracked */
    unlock_and_wake();

    uint32_t serial = 0;
    int pid = session_spawn(line, name, as_user, &serial);

    rmutex_lock(&lock);
    launch_started(pid, name);
    if (e && e->used && !e->pid && !strcmp(e->app, name)) {        /* still ours */
        if (pid < 0) {                          /* arguments that came while it was being started are lost */
            if (e->count) open_lost(e);
            inst_drop(e);
        } else {
            inst_bind(e, pid, serial);
            for (int i = 0; i < norder; i++) {      /* it may have made its window already */
                struct win *nw = by_id(order[i]);
                if (nw && nw->owner == pid && nw->owner_serial == e->serial) { instance_shown(e, nw); break; }
            }
        }
    }
    unlock_and_wake();
    return pid;
}

/* Show in Files, for a program that may not pass arguments to a launch (C3_show_in_files). The system call has
 * found the path; this checks the moment: the caller's window has the focus and got a real click or key press that
 * nothing has used yet (the one full screen takes, fullscreen.h), the screen is unlocked and no question of the
 * system is up. */
int win_files_show(const char *path)
{
    char *line = kmalloc(CMDLINE_MAX);
    if (!line || !show_files_line(path, line, CMDLINE_MAX)) {
        kfree(line);
        return -1;
    }
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    rmutex_lock(&lock);
    struct win *w = by_id(focus_id);
    bool ok = w && w->owner == me->id && w->owner_serial == me->serial && !w->trusted &&
              session_state() == SESSION_ACTIVE && !session_shield() && !system_prompt() &&
              w->press.fresh && millis() - w->press.ms <= FS_PRESS_MS;
    if (ok) fs_used(&w->press);                 /* one press, one window */
    unlock_and_wake();
    ok = ok && win_launch(line) >= 0;
    kfree(line);
    return ok ? 0 : -1;
}

/* ---- hand-off between apps (gui/handoff.c): what needs the windows ---- */
/* id 0: whichever window of the caller has the focus. With an id, a dialog is to stand over that window: one that
 * is a dialog itself, has one, or is the desktop takes none */
static bool gesture(int id)
{
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    rmutex_lock(&lock);
    struct win *w = by_id(focus_id);
    bool ok = w && (!id || (w->id == id && !w->over && !has_over(id) && !is_bottom(w))) && w->owner == me->id && w->owner_serial == me->serial && !w->trusted &&
              session_state() == SESSION_ACTIVE && !session_shield() && !system_prompt() &&
              w->press.fresh && millis() - w->press.ms <= FS_PRESS_MS;
    if (ok) fs_used(&w->press);                 /* one press, one hand-off or dialog */
    unlock_and_wake();
    return ok;
}

bool win_handoff_gesture(void) { return gesture(0); }

/* A key or button press in `id`, the focused window, within `ms`, used or not: for a question that gives the
 * app nothing back (saving a web password, which comes when the next page has loaded). One press, one question. */
bool win_recent_press(int id, uint32_t ms)
{
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    rmutex_lock(&lock);
    struct win *w = by_id(focus_id);
    bool ok = w && w->id == id && !w->over && !has_over(id) && !is_bottom(w) && w->owner == me->id &&
              w->owner_serial == me->serial && !w->trusted && session_state() == SESSION_ACTIVE && !session_shield() &&
              !system_prompt() && w->press.ms && w->press.ms != w->save_press && millis() - w->press.ms <= ms;
    if (ok) w->save_press = w->press.ms;
    unlock_and_wake();
    return ok;
}

/* ---- the Open dialog of sandboxed apps (gui/filepick.c): what needs the windows ---- */
bool win_gesture_in(int id) { return id > 0 && gesture(id); }

void win_filepick_event(int id, int request, bool chosen)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) push_event(w, &(struct win_event){ .type = WIN_EV_FILE_PICKED, .button = chosen,
                                                  .key = (uint32_t)request });
    unlock_and_wake();
}

void win_keyapp_event(int id, int request, int result)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) push_event(w, &(struct win_event){ .type = WIN_EV_KEYAPP, .button = (uint8_t)result,
                                                  .key = (uint32_t)request });
    unlock_and_wake();
}

/* The app is brought forward, started if no instance can take what waits (which then takes it at its start). A
 * running one is told; no argument goes with the launch. */
void handoff_host_deliver(const char *app, int uid)
{
    rmutex_lock(&lock);
    struct win *w = instance_window(app, uid, true);
    if (w && may_raise(w)) raise_app(w);
    bool start = !w && !inst_starting(&instances, app, uid);
    if (w) push_event(w, &(struct win_event){ .type = WIN_EV_HANDOFF });
    unlock_and_wake();
    if (start && launch(app, true) < 0) notify_system_kind(NOTIFY_ERROR, "Could not open", app);
}

int win_set_document(int id, const char *path)
{
    if (!path || strlen(path) >= VPATH_MAX) return -1;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) strlcpy(w->doc, path, sizeof(w->doc));
    unlock_and_wake();
    return w ? 0 : -1;
}

int win_take_open(char *out, int max)
{
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    rmutex_lock(&lock);
    struct inst *e = inst_by_task(&instances, me->id, me->serial);
    int n = e && max > 0 ? inst_take(e, out, (size_t)max) : 0;
    unlock_and_wake();
    return n;
}

/* ---- drawing ---- */
/* Row j of s, which lies in a corner zone of radius r, k rows from the zone's inner edge: the pixels between
 * the corners are copied, those of the two corners are blended with what is below along the arc */
static void blit_corner_row(struct gfx_surface *d, int dx, int dy, const struct gfx_surface *s, int r, int j, int k)
{
    int inset16;
    {   /* the circle's horizontal half-extent at this row (1/16 px), measured from the corner circle's center */
        int yy = k * 16 + 8, rr = r * 16;
        int v = rr * rr - yy * yy, ext = 0;
        if (v > 0) { int x = 0, bit = 1 << 15; while (bit) { if ((x + bit) * (x + bit) <= v) x += bit; bit >>= 1; } ext = x; }
        inset16 = rr - ext;                         /* distance from the window edge to the arc */
    }
    if (dy + j < d->cy0 || dy + j >= d->cy1) return;
    gfx_blit(d, dx + r, dy + j, s, r, j, s->w - 2 * r, 1);         /* between the corners: a plain copy */
    for (int i = 0; i < s->w; i++) {
        if (i == r && s->w > 2 * r) i = s->w - r;
        int e = i < r ? i : (s->w - 1 - i < r ? s->w - 1 - i : -1);
        int cov = 255;
        if (e >= 0) {
            int c = (e * 16 + 8) - inset16 + 8;     /* 0.5 px blend zone around the arc */
            cov = c <= 0 ? 0 : (c >= 16 ? 255 : c * 255 / 16);
        }
        int X = dx + i, Y = dy + j;
        if (X < d->cx0 || Y < d->cy0 || X >= d->cx1 || Y >= d->cy1 || !cov) continue;
        uint32_t c = s->px[j * s->stride + i];
        if (cov == 255) d->px[Y * d->stride + X] = c;
        else {
            uint32_t o = d->px[Y * d->stride + X];
            unsigned a = (unsigned)cov, ia = 255 - a;
            d->px[Y * d->stride + X] = ((((o >> 16) & 255) * ia + ((c >> 16) & 255) * a) / 255 << 16) |
                                       ((((o >> 8) & 255) * ia + ((c >> 8) & 255) * a) / 255 << 8) |
                                       (((o & 255) * ia + (c & 255) * a) / 255);
        }
    }
}

static void blit_rounded_bottom(struct gfx_surface *d, int dx, int dy, const struct gfx_surface *s, int r)
{
    gfx_blit(d, dx, dy, s, 0, 0, s->w, s->h - r);
    /* last r rows: take the pixels but apply the corner shape by blending with what is below */
    for (int j = s->h - r; j < s->h; j++) blit_corner_row(d, dx, dy, s, r, j, j - (s->h - r));
}

/* All four corners rounded: a window without a title bar, whose client area is the whole frame */
static void blit_rounded(struct gfx_surface *d, int dx, int dy, const struct gfx_surface *s, int r)
{
    gfx_blit(d, dx, dy + r, s, 0, r, s->w, s->h - 2 * r);
    for (int j = 0; j < r; j++) blit_corner_row(d, dx, dy, s, r, j, r - 1 - j);
    for (int j = s->h - r; j < s->h; j++) blit_corner_row(d, dx, dy, s, r, j, j - (s->h - r));
}

/* A window on the screen, in real pixels. It is rounded from its own corner, so that its size does not change
 * when it moves (docs/graphics/ui-scale.md): x, y the corner, w x h the frame, the client area begins 'top' rows down. */
struct wgeo { int x, y, w, h, top, ch; };
static struct wgeo geo(const struct win *w)
{
    struct wgeo g = { .x = PX(w->x), .y = PX(w->y), .w = PX(w->w), .top = PX(top_h(w)), .ch = PX(w->h) };
    g.h = g.top + g.ch;
    return g;
}
/* The logical pixel of the client area that the pointer is on */
static int client_x(const struct win *w) { return UNPX(rmx - PX(w->x)); }
static int client_y(const struct win *w) { return ui_pct == 100 ? my - w->y - top_h(w) : UNPX(rmy - PX(w->y) - PX(top_h(w))); }

/* ---- flat, colorful system style ---- */
static int top_h(const struct win *w) { return tabbed(w) ? 0 : title_h(w); }
/* A menu in a window of its own (WIN_F_POPUP, which counts only without a title bar) */
static bool is_popup(const struct win *w) { return !title_h(w) && (w->flags & WIN_F_POPUP); }
/* Corner radius of the frame: square in full screen, for a popup, and for a window without a title bar that
 * covers the screen (below the top bar, or all of it), whose corners would show what is behind it. A maximized
 * window is rounded like any other: it keeps its frame, which sets it apart from the top bar. */
static int win_radius(const struct win *w)
{
    bool covers = !title_h(w) && w->w >= GUI_W && w->h >= GUI_H - PANEL_H;
    return w->full || covers || is_popup(w) || is_overlay(w) || w->flags & WIN_F_COVER ? 0 : RADIUS;
}

static int cpu_pct;
static void update_cpu(void)
{
    static uint64_t last_wall, last_idle;
    uint64_t now = platform_time_us();
    if (now - last_wall < 900000) return;              /* asked about once a second */
    uint64_t idle = smp_idle_us();
    if (last_wall) {
        uint64_t dw = now - last_wall, di = idle - last_idle;
        int p = 100 - (int)(di * 100 / (dw ? dw : 1));
        cpu_pct = p < 0 ? 0 : (p > 100 ? 100 : p);
    }
    last_wall = now; last_idle = idle;
}

/* ---- popups: the start menu (its list and the "All apps" grid), quick controls, the power menu, a window's menu ----
 * Look and sizes: docs/ui/design-system.md, "Start menu" and "Menu". */
enum { P_NONE, P_START, P_APPS, P_QUICK, P_POWER, P_WINMENU, P_WINLIST, P_PRIVACY, P_DOCKMENU, P_MORE, P_ABOUT, P_KEYS, P_SHARE, P_SOUND, P_WIFI, P_BT, P_BATTERY };
/* win_id: the window whose menus the bar shows (P_WINMENU, P_ABOUT, P_KEYS). idx: that menu's place in the bar;
 * in P_PRIVACY and P_SHARE the x of what was clicked. sel: the row chosen with the keys (-1: none). app: the app of a
 * popup of the dock (P_WINLIST, P_DOCKMENU). */
static struct { int kind, win_id, idx, sel; char app[INST_APP_MAX];
                int scroll, scroll_max;     /* the window list (window_rows); scroll -1: not looked at yet */
} pop = { .sel = -1 };
/* A popup with rows that the keys walk through */
static bool is_menu(int kind) { return kind == P_WINMENU || kind == P_WINLIST || kind == P_DOCKMENU || kind == P_MORE; }
static int pop_hot = -1;                /* what the pointer was on when the popup was last looked at (popup_probe) */
static char start_q[16];                /* typed into the search field of the start menu, in lower case */
static int start_qn;

/* The apps of the start menu in the order of the design. pinned: also a row of the list; the others are
 * only in "All apps". An app that is not in this image is left out (start_shown). */
struct start_app { const char *label, *cmd; bool pinned; };
static const struct start_app start_apps[] = {
    { "Files", "explorer", true }, { "Terminal", "terminal", true }, { "Editor", "editor", true },
    { "Photos", "photos", true },
    { "Task Manager", "taskmgr", true }, { "KeyApp", "keyapp", true }, { "Music", "music", true },
    { "Clock", "clock", true },
    { "Settings", "prefs", false }, { "Software", "software", false }, { "Video", "video", false },
    { "Notes", "notes", false }, { "Sticky Notes", "stickynotes", false },
};
#define NSTART ((int)(sizeof(start_apps) / sizeof(start_apps[0])))
enum { ACT_NONE, ACT_PREFS = 1, ACT_ABOUT, ACT_ALLAPPS, ACT_LOCK, ACT_LOGOUT, ACT_RESTART, ACT_SHUTDOWN, ACT_SHARE_STOP, ACT_SHARE_PREFS,
       ACT_CLOSE_WIN = 0x20, ACT_QUIT, ACT_MINIMISE, ACT_MAXIMISE, ACT_ABOUT_APP, ACT_KEYS, ACT_WINDOW,
       ACT_NEW_WINDOW, ACT_KEEP, ACT_UNKEEP, ACT_DOCK_QUIT, ACT_MORE_APP = 0x40,
       ACT_START = 0x100, ACT_APP = 0x1000 };
/* One row of a menu. icon: a 12 px glyph (include/icons.h); app: the command of an app, whose 16 px app_icon is shown
 * (NULL: the letter tile) */
#define POPUP_ROWS 32                   /* the most rows of a popup that is a list */
_Static_assert(APPMENU_MENU_ITEMS <= POPUP_ROWS && APPMENU_KEY <= 16, "an app's menu fits a popup");
struct ditem { char label[48]; char key[16]; uint8_t sep, disabled, mark, check, info; int action, win; const char *icon, *app; const void *app_icon; };
#define START_FIXED 10                  /* the most rows of the start menu below the apps, separators included */
#define HOT_BACK (-2)                   /* popup_probe: the back button of the "All apps" view */

/* Lock and log out come from the session code (include/session.h), which is not in every tree: without it
 * the two rows are left out. */
__attribute__((weak)) int session_lock(void);
__attribute__((weak)) void session_input_seen(void);
__attribute__((weak)) void session_idle_tick(void);
__attribute__((weak)) int session_logout(void);
__attribute__((weak)) int session_user(struct user *out);      /* the signed-in user; 0, or -1 when nobody is */

/* ---- top bar ----
 * A thin flat strip (include/uitheme.h, "top bar"): the system logo (it opens the Start menu), the menus of the
 * window that has the keyboard (of the desktop when none has; docs/graphics/gui.md, "The top bar"), and on the right the
 * status blocks (icon and text) and the quick controls cell. The text of every block has a fixed number of
 * characters in a fixed-width font, so a block never changes size and nothing moves when a value changes. */
#define CELL      UI_BAR_CELL
#define BLK_TEXT  (UI_BLOCK_PAD + UI_GLYPH + UI_BLOCK_ICON_GAP)     /* x of a block's text */
#define TITLE_PAD 8                                                 /* left and right of a menu's title */
static int blk_w(const char *text, bool icon) { return (icon ? BLK_TEXT : UI_BLOCK_PAD) + gfx_text_width(UI_FONT_BAR, text) + UI_BLOCK_PAD; }

/* What groups windows into one cell of the dock: the app's id, or for an app inside the kernel its task's name */
static const char *app_of(const struct win *w)
{
    const char *app = w->app[0] ? w->app : tasks[w->owner].name;
    return strcmp(app, "fileinfo") ? app : "explorer";          /* the Info window is one of Files' */
}

#define REC_PAD   8             /* the recording cell of the bar: around and between its parts */
#define REC_STOP  8             /* ... and the stop square */
struct bar_layout { int logo_x; struct win *win; int nmenus;
                    struct { int type, src, x, w; const char *title; } menu[BARMENU_MAX];
                    int share_x, bell_x, cpu_x, cpu_w, ram_x, ram_w, net_x, net_w, wifi_x, snd_x, bt_x, bat_x, bat_w, clk_x, clk_w, pwr_x;    /* w 0: no room */
                    int rec_x, rec_w, rec_id; char rec[8];              /* the recording cell; rec_w 0: none */
                    char cpu[8], ram[16], net[12], clk[24];
                    struct privsign sign[PRIV_KINDS]; int nsigns; };

/* Is the window an entry of its app in the dock? (chips_update) */
static bool has_chip(const struct win *w) { return w->chip; }

/* The network block of a bar, for the login and lock screen: the name of the interface that is up, or
 * "no net" (netinfo.h: single words kept current, no lock) */
const char *gui_net_label(void)
{
    static char name[NET_NAME_LEN];
#ifdef DESIGN_SAMPLE
    strlcpy(name, "eth0", sizeof(name));
#else
    if (net_online()) net_status_name(name);
    else strlcpy(name, "no net", sizeof(name));
#endif
    return name;
}

/* The windows of the app that have their own entry, in the order they were opened: the one after `after`
 * (NULL: the first), or NULL */
static struct win *app_next(const char *app, const struct win *after)
{
    for (struct win *w = after ? after->next : wins_first; w; w = w->next)
        if (w->used && has_chip(w) && base_of(w) == w && !strcmp(app_of(w), app)) return w;
    return NULL;
}

/* How many there are; *oldest the first of them, or NULL */
static int app_windows(const char *app, struct win **oldest)
{
    int n = 0;
    *oldest = app_next(app, NULL);
    for (struct win *w = *oldest; w; w = app_next(app, w)) n++;
    return n;
}

/* The window whose menus the bar shows: the one with the keyboard, else the desktop; NULL during a question of
 * the system, which has no menus. */
static struct win *menu_window(void)
{
    struct win *f = by_id(focus_id);
    /* an overlay has no menus: those of the topmost ordinary window under it stay */
    if (f && (f->flags & WIN_F_OVERLAY)) {
        f = NULL;
        for (int i = norder - 1; i >= 0 && !f; i--) {
            struct win *w = by_id(order[i]);
            if (w && !w->minimized && !is_bottom(w) && !(w->flags & WIN_F_OVERLAY)) f = w;
        }
    }
    if (f) f = base_of(f);
    if (f && f->trusted) return NULL;
    if (f && !f->minimized && !is_bottom(f)) return f;
    struct win *d = norder ? by_id(order[0]) : NULL;
    return d && is_bottom(d) ? d : NULL;
}

static void bar_layout(struct bar_layout *b)
{
    b->logo_x = 0;
    b->win = menu_window();
    b->nmenus = 0;
    int left = CELL;
    if (b->win) {
        struct barmenu list[BARMENU_MAX];
        b->nmenus = barmenu_list(&b->win->menu, is_bottom(b->win), list);
        for (int i = 0; i < b->nmenus; i++) {
            b->menu[i].type = list[i].type;
            b->menu[i].src = list[i].src;
            b->menu[i].title = list[i].title;
            b->menu[i].x = left;
            b->menu[i].w = gfx_text_width(UI_FONT_BAR, list[i].title) + 2 * TITLE_PAD;
            left += b->menu[i].w;
        }
    }
    /* Texts of a fixed number of characters: "12%", "0.62G", "eth0", "Thu 24 Dec 13:27" */
    ksnprintf(b->cpu, sizeof(b->cpu), "%2d%%", cpu_pct > 99 ? 99 : cpu_pct);
    /* GiB in hundredths, from Task Manager's figure and rounded as it rounds */
    unsigned g100 = (unsigned)(((uint64_t)mem_used_kb() * 100 + (1u << 19)) >> 20);
    ksnprintf(b->ram, sizeof(b->ram), "%u.%02uG", g100 / 100, g100 % 100);
    /* netinfo.h: the name and the flag are single words the network layer keeps current: no lock is taken here */
    if (net_online()) net_status_name(b->net);
    else strlcpy(b->net, "no net", sizeof(b->net));
    uint32_t tm = time_now();
    if (tm) {
        static const char *const days[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        static const char *const months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
        struct datetime d;
        time_to_date(time_local(tm), &d);
        int n = ksnprintf(b->clk, sizeof(b->clk), "%s %u %s ", days[d.weekday % 7], d.day, months[(d.month + 11) % 12]);
        if (setting_get_int("menubar.clock24", 1)) ksnprintf(b->clk + n, sizeof(b->clk) - (size_t)n, "%02u:%02u", d.hour, d.minute);
        else ksnprintf(b->clk + n, sizeof(b->clk) - (size_t)n, "%02u:%02u %s", d.hour % 12 ? d.hour % 12 : 12, d.minute, d.hour < 12 ? "AM" : "PM");
    } else {                                                    /* the clock is not set: time since boot */
        uint32_t sec = (uint32_t)(platform_time_us() / 1000000u);
        ksnprintf(b->clk, sizeof(b->clk), "up %02u:%02u:%02u", sec / 3600 % 100, sec / 60 % 60, sec % 60);
    }
#ifdef DESIGN_SAMPLE                                            /* the values of the design boards, for tools/design/design-check.py */
    strlcpy(b->cpu, "12%", sizeof(b->cpu)); strlcpy(b->ram, "0.62G", sizeof(b->ram));
    strlcpy(b->net, "eth0", sizeof(b->net)); strlcpy(b->clk, "Thu 24 Dec 13:27", sizeof(b->clk));
#endif
    int r = GUI_W;
    b->pwr_x = r - CELL; r = b->pwr_x - UI_BLOCK_GAP;
    b->clk_w = blk_w(b->clk, false); b->clk_x = r - b->clk_w; r = b->clk_x - UI_BLOCK_GAP;
    b->bat_w = battery_gui_width();             /* the battery, just left of the clock */
    b->bat_x = r - b->bat_w;
    if (b->bat_w) r = b->bat_x - UI_BLOCK_GAP;
    b->snd_x = -1;                              /* the speaker, left of the battery */
    if (sound_gui_present()) { b->snd_x = r - CELL; r = b->snd_x - UI_BLOCK_GAP; }
    b->bt_x = -1;                               /* Bluetooth, left of the speaker */
    if (bt_gui_present()) { b->bt_x = r - CELL; r = b->bt_x - UI_BLOCK_GAP; }
    b->wifi_x = -1;                             /* Wi-Fi, left of Bluetooth, while there is an adapter */
    if (wifi_gui_present()) { b->wifi_x = r - CELL; r = b->wifi_x - UI_BLOCK_GAP; }
    /* a narrow screen drops the network, then the memory, then the CPU figure; never a menu */
    b->net_w = blk_w(b->net, true); b->ram_w = blk_w(b->ram, true); b->cpu_w = blk_w(b->cpu, true);
    int room = r - left - CELL - UI_BLOCK_GAP;                  /* what is left for the three, the bell taken off */
    if (b->net_w + b->ram_w + b->cpu_w + 3 * UI_BLOCK_GAP > room) b->net_w = 0;
    if (b->ram_w + b->cpu_w + 2 * UI_BLOCK_GAP > room) b->ram_w = 0;
    if (b->cpu_w + UI_BLOCK_GAP > room) b->cpu_w = 0;
    b->net_x = r - b->net_w; if (b->net_w) r = b->net_x - UI_BLOCK_GAP;
    b->ram_x = r - b->ram_w; if (b->ram_w) r = b->ram_x - UI_BLOCK_GAP;
    b->cpu_x = r - b->cpu_w; if (b->cpu_w) r = b->cpu_x - UI_BLOCK_GAP;
    b->bell_x = r - CELL;
    struct user me;                             /* the sharing cell, while folders of this user are served */
    b->share_x = session_user && !session_user(&me) && share_listening(me.uid) ? b->bell_x - CELL : -1;
    /* the privacy signs end the right group on its left: nothing else moves when one appears */
    b->nsigns = privsign_layout((b->share_x >= 0 ? b->share_x : b->bell_x) - UI_BLOCK_GAP, b->sign);
    b->rec_w = 0;
    for_each_win(rw) {
        if (!rw->recording) continue;
        uint32_t sec = (now_ms() - rw->recording_since) / 1000;
        ksnprintf(b->rec, sizeof(b->rec), "%02u:%02u", sec / 60 % 100, sec % 60);
        int left = b->share_x >= 0 ? b->share_x : b->bell_x;                                   /* left of the bell, the sharing cell and every sign */
        for (int k = 0; k < b->nsigns; k++) if (b->sign[k].x < left) left = b->sign[k].x;
        b->rec_w = REC_PAD + REC_STOP + REC_PAD + gfx_text_width(GFX_SMALL, b->rec) + REC_PAD;
        b->rec_x = left - UI_BLOCK_GAP - b->rec_w;
        b->rec_id = rw->id;
        break;
    }
}

/* White on red over the whole height of the bar: a stop square and the time recorded */
static void draw_recording_cell(struct gfx_surface *s, const struct bar_layout *b)
{
    if (!b->rec_w) return;
    gfx_fill(s, b->rec_x, 0, b->rec_w, PANEL_H, UI_DS_RED);
    gfx_fill(s, b->rec_x + REC_PAD, (PANEL_H - REC_STOP) / 2, REC_STOP, REC_STOP, GFX_RGB(255, 255, 255));
    gfx_text(s, GFX_SMALL, b->rec_x + REC_PAD + REC_STOP + REC_PAD, (PANEL_H - gfx_font_height(GFX_SMALL)) / 2, b->rec,
             GFX_RGB(255, 255, 255));
}

/* The menu title at x, or -1 */
static int bar_menu_at(const struct bar_layout *b, int x)
{
    for (int i = 0; i < b->nmenus; i++)
        if (x >= b->menu[i].x && x < b->menu[i].x + b->menu[i].w) return i;
    return -1;
}

/* A status block as tall as the bar: an icon (or none: NULL) and text. fill 0: text on the bar itself. */
static void block(struct gfx_surface *s, int x, int w, uint32_t fill, const char *icon, const char *text)
{
    if (!w) return;
    uint32_t fg = fill ? DS(ON_ACCENT) : DS(TEXT);
    if (fill) gfx_fill(s, x, 0, w, PANEL_H, fill);
    if (icon) icon12(s, icon, x + UI_BLOCK_PAD, (PANEL_H - ICON12) / 2, fg);
    gfx_text(s, UI_FONT_BAR, x + (icon ? BLK_TEXT : UI_BLOCK_PAD), (PANEL_H - gfx_font_height(UI_FONT_BAR)) / 2, text, fg);
}

/* A square icon cell. on: filled with the accent (open menu). fill 0: no fill. */
static void cell(struct gfx_surface *s, int x, const char *icon, int size, uint32_t fill, uint32_t fg, bool on)
{
    bool hot = mx >= x && mx < x + CELL && my < PANEL_H;
    if (on) { fill = UI_DS_PINK; fg = DS(ON_ACCENT); }
    else if (hot && !fill) fill = DS(HOVER);                             /* a filled cell does not change */
    if (fill) gfx_fill(s, x, 0, CELL, PANEL_H, fill);
    icon_draw(s, size, icon, x + (CELL - size) / 2, (PANEL_H - size) / 2, fg);
}

static void draw_bar(void)
{
    struct gfx_surface *s = &scene;
    const int scale = s->scale;
    s->scale = 0;
    gfx_fill_real(s, 0, 0, screen_w, PX(PANEL_H), DS(BAR_BG));
    s->scale = scale;
    struct bar_layout b;
    bar_layout(&b);
    cell(s, b.logo_x, "logo", UI_DS_BAR_LOGO, 0, DS(TEXT_PINK), pop.kind == P_START || pop.kind == P_APPS);
    for (int i = 0; i < b.nmenus; i++) {
        bool open = (pop.kind == P_WINMENU || pop.kind == P_ABOUT || pop.kind == P_KEYS) && pop.idx == i;
        bool hot = my < PANEL_H && bar_menu_at(&b, mx) == i;
        if (open || hot) gfx_fill(s, b.menu[i].x, 0, b.menu[i].w, PANEL_H, open ? UI_DS_PINK : DS(HOVER));
        gfx_text(s, UI_FONT_BAR, b.menu[i].x + TITLE_PAD, (PANEL_H - gfx_font_height(UI_FONT_BAR)) / 2, b.menu[i].title,
                 open ? DS(ON_ACCENT) : DS(TEXT));
    }
    block(s, b.cpu_x, b.cpu_w, UI_DS_TEAL, "chart", b.cpu);
    block(s, b.ram_x, b.ram_w, UI_DS_YELLOW, "mem", b.ram);
    block(s, b.net_x, b.net_w, 0, "net", b.net);
    block(s, b.clk_x, b.clk_w, 0, NULL, b.clk);
    if (b.bat_w)
        battery_gui_draw(s, b.bat_x, PANEL_H, dark,
                         pop.kind == P_BATTERY || (mx >= b.bat_x && mx < b.bat_x + b.bat_w && my < PANEL_H));
    if (b.snd_x >= 0) {
        bool red;
        const char *icon = sound_cell_icon(&red);
        /* while its popup is open the cell keeps the hover fill, not the accent */
        cell(s, b.snd_x, icon, ICON12, pop.kind == P_SOUND ? DS(HOVER) : 0, red ? DS(TEXT_RED) : DS(TEXT), false);
    }
    if (b.wifi_x >= 0) {                                        /* its sign has a faint part: drawn by gui/wifi.c */
        if (pop.kind == P_WIFI || (mx >= b.wifi_x && mx < b.wifi_x + CELL && my < PANEL_H))
            gfx_fill(s, b.wifi_x, 0, CELL, PANEL_H, DS(HOVER));
        wifi_cell_draw(s, b.wifi_x + (CELL - ICON12) / 2, (PANEL_H - ICON12) / 2, dark);
    }
    if (b.bt_x >= 0) {
        bool off;
        const char *icon = bt_cell_icon(&off);
        cell(s, b.bt_x, icon, ICON12, pop.kind == P_BT ? DS(HOVER) : 0, off ? DS(DISABLED) : DS(TEXT), false);
        if (off) icon12(s, BT_STRIKE_ICON, b.bt_x + (CELL - ICON12) / 2, (PANEL_H - ICON12) / 2, DS(DIM));
    }
    cell(s, b.pwr_x, "quick", ICON12, UI_DS_BLUE, DS(ON_ACCENT), pop.kind == P_QUICK || pop.kind == P_POWER);   /* quick controls */
    notify_set_bell(b.bell_x, 0, CELL, PANEL_H);               /* notify.c paints the bell into this slot */
    if (b.share_x >= 0) cell(s, b.share_x, "share", ICON12, UI_DS_TEAL, DS(ON_ACCENT), pop.kind == P_SHARE);
    for (int i = 0; i < b.nsigns; i++) privsign_draw(s, &b.sign[i], 0);   /* last: no menu covers one */
    draw_recording_cell(s, &b);
}

/* ---- popup content and geometry ---- */
static bool have_session(void)
{
#ifdef DESIGN_SAMPLE                    /* the boards show the two rows */
    return true;
#else
    return session_lock && session_logout;
#endif
}

/* App i of the menu: the system's own (start_apps, then the app folders), then the installed ones; all but the
 * pinned ones of start_apps are only in "All apps".
 * False past the end. The strings and the icon stay valid until the list of installed apps changes. */
struct menu_app { const char *label, *cmd; const void *icon; bool pinned, hidden; };

/* The list of an app's windows (P_WINLIST) */
#define WINLIST_MARK_W  10          /* the mark in front of a title */
#define WINLIST_PAD     8           /* left of the mark and right of the title */
#define WINLIST_GAP     6           /* between mark and title */
#define WINLIST_MIN_W   184
#define WINLIST_MAX_W   320
#define WINLIST_EXTRA_W (2 * UI_DS_BORDER + 2 * WINLIST_PAD + WINLIST_MARK_W + WINLIST_GAP)   /* all but the title */
enum { MARK_NONE, MARK_ACTIVE, MARK_MINIMIZED };
#define WINLIST_ROWS    12          /* windows shown at once; a longer list scrolls (window_rows) */
static bool app_at(int i, struct menu_app *a)
{
    struct pkg_menu_item pm;
    if (i < NSTART) {
        *a = (struct menu_app){ start_apps[i].label, start_apps[i].cmd, appicon_builtin(start_apps[i].cmd), start_apps[i].pinned, false };
        return true;
    }
    if (i < NSTART + discovered_app_count) {
        const struct discovered_app *d = &discovered_apps[i - NSTART];
        *a = (struct menu_app){ d->label, d->cmd, d->icon ? d->icon : appicon_builtin(d->cmd), false, false };
        return true;
    }
    if (pkg_menu_item(i - NSTART - discovered_app_count, &pm)) return false;
    *a = (struct menu_app){ pm.label, pm.cmd, pm.icon, false, pm.command_line };
    return true;
}

/* One of the system's own apps must be in this image: a program, or a command where the apps are linked into
 * the kernel. */
static bool app_present(int i, const struct menu_app *a)
{
    if (a->hidden) return false;        /* a command-line program: opening it would show nothing */
    if (proc_app_absent(a->cmd)) return false;
#ifndef DESIGN_SAMPLE                   /* the boards show apps that are not in every image */
    if (i < NSTART + discovered_app_count && !sysimg_find(a->cmd) && !shell_find_cmd(a->cmd)) return false;
#endif
    return true;
}

/* Is app i, which is a, shown? It is in this image, and while something is typed, the name has it. */
static bool start_shown(int i, const struct menu_app *a, bool grid)
{
    if (!app_present(i, a)) return false;
    if (!start_qn) return grid || a->pinned;
    for (const char *p = a->label; *p; p++) {
        int k = 0;
        while (k < start_qn && p[k] && (p[k] | 0x20) == start_q[k]) k++;
        if (k == start_qn) return true;
    }
    return false;
}

_Static_assert(WIN_ICON_BYTES == APPICON_BYTES, "include/win.h says how large an app icon is");

/* The `index`th app that "All apps" shows, for quick search (include/win.h): 1 filled, 0 past the end */
int win_app_list_at(int index, struct win_app *out)
{
    struct menu_app a;
    int found = 0;
    rmutex_lock(&lock);
    for (int i = 0, n = 0; !found && app_at(i, &a); i++) {
        if (!app_present(i, &a) || n++ != index) continue;
        memset(out, 0, sizeof(*out));
        strlcpy(out->name, a.label, sizeof(out->name));
        strlcpy(out->cmd, a.cmd, sizeof(out->cmd));
        if (a.icon) {                               /* a package's may be of the shorter format 2 */
            out->icon_len = (uint32_t)appicon_length(a.icon);
            memcpy(out->icon, a.icon, out->icon_len);
        }
        found = 1;
    }
    rmutex_unlock(&lock);
    return found;
}

/* Append a row (label NULL: a separator) */
static void item(struct ditem *d, int *n, int max, const char *label, int action, const char *icon, const char *app)
{
    if (*n >= max) return;
    struct ditem *it = &d[(*n)++];
    if (!label) { it->sep = 1; return; }
    strlcpy(it->label, label, sizeof(it->label));
    it->action = action; it->icon = icon; it->app = app;
}

/* ---- who uses the camera, the microphone or the screen (P_PRIVACY, docs/ui/privacy-indicator.md) ---- */
#define PRIVACY_PAD     8           /* left and right of a row */
#define PRIVACY_GAP     8           /* between its icon, its name and each of the signs */
static struct privsign_app privacy_rows[PRIVSIGN_APPS_MAX];     /* what build_popup listed last */

/* One row per app: the app's name and icon when it is one the menu knows, else the name as reported */
static void privacy_items(struct ditem *d, int *n, int max)
{
    int count = privsign_apps(privacy_rows);
    for (int i = 0; i < count && *n < max; i++) {
        struct ditem *it = &d[(*n)++];
        const char *name = privacy_rows[i].name, *label = name;
        struct menu_app a;
        for (int k = 0; app_at(k, &a); k++)
            if (!strcmp(a.cmd, name)) { label = a.label; it->app_icon = a.icon; break; }
        strlcpy(it->label, label, sizeof(it->label));
        it->app = name;
        it->win = i;
    }
}

/* A click on a row: Settings > Privacy with that app selected */
static void choose_privacy(int row)
{
    const char *name = privacy_rows[row].name;
    char line[16 + PRIV_ID_MAX];
    /* a name with a space is not one app id: the page alone */
    bool one = !strchr(name, ' ');
    ksnprintf(line, sizeof(line), "prefs privacy%s%s", one ? " " : "", one ? name : "");
    win_launch(line);
}

/* ---- the dock ----
 * A box against one edge of the screen with the apps that are kept there, the other open apps and the Trash
 * (docs/ui/dock.md). Its geometry is gui/dock.c's and its look gui/dockview.c's; here are the windows behind it. */
static struct {
    int edge, hide;
    bool small, revealed;                   /* revealed: shown over the windows while the pointer is on it */
    char kept[DOCK_KEPT][DOCK_ID];
    int nkept;
    struct display_rect area;               /* what the last frame drew of it; empty: hidden */
    struct dock_rect box;                   /* its box there, for the pointer */
} dk = { .edge = DOCK_BOTTOM, .hide = DOCK_HIDE_MAXIMISED };
static struct { bool down, drag; int kind, x, y; char app[DOCK_ID]; } dpress;       /* a button held on a cell */
/* The one drawn, and the one asked about. Their arrays grow with the open apps; most desktops never need more
 * than the first ones. */
#define DOCK_FIRST 32
static struct dockview_app dapp_first[2][DOCK_FIRST];
static struct dock_cell dcell_first[2][DOCK_FIRST + 2];
static struct dockview dview = { .app = dapp_first[0], .cap = DOCK_FIRST,
                                 .plan = { .cell = dcell_first[0], .cells_max = DOCK_FIRST + 2 } };
static struct dockview dquery = { .app = dapp_first[1], .cap = DOCK_FIRST,
                                  .plan = { .cell = dcell_first[1], .cells_max = DOCK_FIRST + 2 } };
_Static_assert(DOCK_ID >= INST_APP_MAX, "an app id fits the dock");

static void dock_settings_load(void)
{
    char csv[256];
    dk.edge = setting_get_int("dock.edge", DOCK_BOTTOM);
    dk.hide = setting_get_int("dock.hide", DOCK_HIDE_MAXIMISED);
    dk.small = !setting_get_int("dock.size", 1);
    if (setting_get_str("dock.apps", csv, sizeof(csv)) < 0) csv[0] = 0;
    dk.nkept = dock_ids_read(csv, dk.kept, DOCK_KEPT);
}

static void dock_save(void)
{
    char csv[256];
    dock_ids_write(csv, sizeof(csv), dk.kept, dk.nkept);
    setting_set_str("dock.apps", csv);
}

static bool single_window(const char *id) { return proc_single_instance(id); }

/* The version "About <app>" shows: of a system app the OS's (as System Settings > About), of one updated on its
 * own or installed its own; "" when the package system knows none (a program started from a file). Read when the
 * popup opens: it may read the disk. */
static char about_version[32];
static void about_read(const char *id)
{
    struct pkg_info info;
    about_version[0] = 0;
    if (!pkg_info(id, &info) && info.version[0]) ksnprintf(about_version, sizeof(about_version), "Version %s", info.version);
}

/* The name and the icon of an app, by the id the loader gave its program, never by a title or a menu, which
 * the app chooses. A loose program (file-) is marked as such, so that it cannot pass for an app of the system
 * by its file name. w: one of its windows, or NULL. installed: it can be started by its id. */
struct app_info { char name[48]; const void *icon; bool installed; };
static void app_info(const char *id, const struct win *w, struct app_info *a)
{
    a->icon = NULL;
    a->installed = false;
    if (!strncmp(id, "file-", 5)) {
        const struct proc *pr = w ? (const struct proc *)tasks[w->owner].proc : NULL;
        const char *file = pr ? pr->exe : id + 5;               /* the task's name is cut short */
        const char *slash = strrchr(file, '/');
        ksnprintf(a->name, sizeof(a->name), "%s%s", NOTIFY_APP_PREFIX, slash ? slash + 1 : file);
        return;
    }
    a->icon = appicon_builtin(id);
    a->installed = (sysimg_find(id) || shell_find_cmd(id)) && !proc_app_absent(id);
    const struct discovered_app *d = discovered_find(id);
    if (d) {
        strlcpy(a->name, d->label, sizeof(a->name));
        if (d->icon) a->icon = d->icon;
        return;
    }
    for (int i = 0; i < NSTART; i++)
        if (!strcmp(id, start_apps[i].cmd)) { strlcpy(a->name, start_apps[i].label, sizeof(a->name)); return; }
    struct pkg_menu_item pm;
    for (int i = 0; !pkg_menu_item(i, &pm); i++)
        if (!strcmp(id, pm.cmd)) {
            strlcpy(a->name, pm.label, sizeof(a->name));
            a->icon = pm.icon;
            a->installed = true;
            return;
        }
    strlcpy(a->name, id, sizeof(a->name));
}

static void app_name(const char *id, const struct win *w, char *out, size_t cap)
{
    struct app_info a;
    app_info(id, w, &a);
    strlcpy(out, a.name, cap);
}

static bool dock_has(const struct dockview *v, const char *id)
{
    for (int i = 0; i < v->napps; i++)
        if (!strcmp(v->app[i].id, id)) return true;
    return false;
}

/* Room for one more app. false: no memory, and the dock goes on without the apps that do not fit. */
static bool dock_reserve(struct dockview *v)
{
    if (v->napps < v->cap) return true;
    int cap = v->cap * 2;
    if (cap > UINT16_MAX) return false;                     /* dock_cell.app */
    struct dockview_app *app = kmalloc_owner((size_t)cap * sizeof(*app), OWNER_KERNEL);
    struct dock_cell *cell = kmalloc_owner((size_t)(cap + 2) * sizeof(*cell), OWNER_KERNEL);
    if (!app || !cell) { kfree(app); kfree(cell); return false; }
    memcpy(app, v->app, (size_t)v->napps * sizeof(*app));
    if (v->cap > DOCK_FIRST) { kfree(v->app); kfree(v->plan.cell); }
    v->app = app;
    v->cap = cap;
    v->plan.cell = cell;                                    /* dock_layout fills it next */
    v->plan.cells_max = cap + 2;
    return true;
}

/* w: the oldest of the app's n windows, or NULL */
static void dock_add(struct dockview *v, const char *id, const struct win *w, int n)
{
    struct app_info info;
    app_info(id, w, &info);
    if (!info.installed && !n) return;                      /* kept, but not in this system (any more) */
    if (!dock_reserve(v)) return;
    struct dockview_app *a = &v->app[v->napps];
    strlcpy(a->id, id, sizeof(a->id));
    strlcpy(a->name, info.name, sizeof(a->name));
    a->icon = info.icon;
    a->windows = (uint8_t)(n > 255 ? 255 : n);
    struct win *f = by_id(focus_id);
    if (f) f = base_of(f);
    a->active = n && f && !f->minimized && !strcmp(app_of(f), id);
    v->napps++;
}

/* The apps of the dock as they are now, and their places: the kept ones, then the others by their oldest window */
static void dock_now(struct dockview *v)
{
    struct win *oldest;
    v->napps = 0;
    for (int i = 0; i < dk.nkept; i++) {
        int n = app_windows(dk.kept[i], &oldest);
        dock_add(v, dk.kept[i], oldest, n);
    }
    v->nkept = v->napps;
    for_each_win(w) {                                       /* oldest first */
        if (!has_chip(w) || base_of(w) != w || dock_has(v, app_of(w))) continue;
        int n = app_windows(app_of(w), &oldest);
        dock_add(v, app_of(w), oldest, n);
    }
    if (push.app[0] && !dock_has(v, push.app)) dock_add(v, push.app, NULL, 0);   /* starting, no window yet */
    dock_layout(&v->plan, v->napps, v->nkept, dk.edge, dk.small, GUI_W, GUI_H, PANEL_H);
    v->hot = v->open = v->drop = v->ghost = v->pushed = -1;
    v->trash_items = trash_count_items();
    v->dark = dark;
}

/* The cell of the app, or of "+N" when the app is behind it; -1: not in the dock */
static int dock_cell_of(const struct dockview *v, const char *id)
{
    for (int i = 0; i < v->plan.ncells; i++) {
        const struct dock_cell *c = &v->plan.cell[i];
        if (c->kind == DOCK_APP && !strcmp(v->app[c->app].id, id)) return i;
    }
    for (int i = 0; i < v->plan.ncells; i++)
        if (v->plan.cell[i].kind == DOCK_MORE && dock_has(v, id)) return i;
    return -1;
}

static bool maximised_shown(void)
{
    for_each_win(w) if (w->maxed && !w->minimized) return true;
    return false;
}

/* May the dock be on the screen at all? Never with a question of the system, which it must not cover */
static bool dock_allowed(void)
{
    return ready && !session_shield() && !gui_trusted_prompt_showing() && !trusted_shown() && full_id < 0 && !screen_covered();
}

static bool dock_shown(void)
{
    if (!dock_allowed()) return false;
    if (dk.revealed || pop.kind == P_DOCKMENU || pop.kind == P_MORE || pop.kind == P_WINLIST) return true;
    return dk.hide == DOCK_HIDE_NEVER || (dk.hide == DOCK_HIDE_MAXIMISED && !maximised_shown());
}

/* The part of the screen for windows: below the bar and beside the dock, unless the dock hides. maximising:
 * the area of a maximised window, over which only a dock that never hides stays. */
static struct display_rect work_area(bool maximising)
{
    struct display_rect r = { 0, PANEL_H, GUI_W, GUI_H };
    if (maximising ? dk.hide != DOCK_HIDE_NEVER : dk.hide == DOCK_HIDE_ALWAYS) return r;
    int t = dock_thickness(dk.small);
    if (dk.edge == DOCK_LEFT) r.x0 += t;
    else if (dk.edge == DOCK_RIGHT) r.x1 -= t;
    else r.y1 -= t;
    return r;
}

/* The view of the dock with what the pointer and the menus do to it */
static void dock_state(struct dockview *v)
{
    dock_now(v);
    bool drag = dpress.down && dpress.drag;
    if (pop.kind == P_DOCKMENU || pop.kind == P_WINLIST) v->open = dock_cell_of(v, pop.app);
    for (int i = 0; pop.kind == P_MORE && i < v->plan.ncells; i++)
        if (v->plan.cell[i].kind == DOCK_MORE) v->open = i;
    if (drag) {
        for (int i = 0; i < v->napps; i++)
            if (!strcmp(v->app[i].id, dpress.app)) v->ghost = i;
        v->gx = mx; v->gy = my;
        if (dock_at(&v->plan, mx, my) >= 0) v->drop = dock_drop_at(&v->plan, v->nkept, mx, my);
    } else if (pop.kind == P_NONE) v->hot = dock_at(&v->plan, mx, my);
    for (int i = 0; push.app[0] && i < v->napps; i++)
        if (!strcmp(v->app[i].id, push.app)) {
            v->pushed = i;
            v->pushed_size = dock_push_size((uint32_t)(platform_time_us() - push.t0), dk.small);
        }
}

/* One frame of the push: its cell changes, and at the end the dock may lose the cell */
static void push_frame(uint64_t now_us)
{
    if (!push.app[0]) return;
    if ((push.stop && now_us >= push.stop) || now_us - push.t0 >= PUSH_MAX_US) {
        push.app[0] = 0;
        push.pid = 0;
        scene_dirty = true;
    } else if (dk.area.x1 > dk.area.x0) {
        damage(dk.area.x0, dk.area.y0, dk.area.x1 - dk.area.x0, dk.area.y1 - dk.area.y0);
    }
}

static struct display_rect dock_rect_of(struct dock_rect r) { return (struct display_rect){ r.x, r.y, r.x + r.w, r.y + r.h }; }

/* Is (x, y) on the dock as it is on the screen? Then it is no window's */
static bool on_dock(int x, int y)
{
    const struct dock_rect *b = &dk.box;
    return x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h && dock_shown();
}

/* Before a frame: what the dock will draw, its label included. The result is also what has to be redrawn when
 * it changes. */
static void dock_prepare(void)
{
    dk.area = (struct display_rect){ 0, 0, 0, 0 };
    dk.box = (struct dock_rect){ 0, 0, 0, 0 };
    if (!dock_shown()) return;
    dock_state(&dview);
    dk.box = dview.plan.box;
    dk.area = dock_rect_of(dview.plan.box);
    struct dock_rect l = dockview_label(&dview);
    if (l.w) dk.area = rect_union(dk.area, dock_rect_of(l));
}

static void dock_damage(struct display_rect r) { if (r.x1 > r.x0) damage(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0); }

/* The top bar and the dock: they show which app has the focus and the titles */
static void focus_bar_damage(void)
{
    if (full_id < 0) damage(0, 0, GUI_W, PANEL_H);
    dock_damage(dk.area);
}

/* The pointer moved: the hover fill and the name, and a hidden dock comes and goes with the pointer */
static void dock_hover(void)
{
    bool held = dpress.down || pop.kind == P_DOCKMENU || pop.kind == P_MORE || pop.kind == P_WINLIST;
    if (dk.revealed && !held && !on_dock(mx, my)) { dk.revealed = false; scene_dirty = true; return; }
    if (!dock_shown()) {
        if (!dock_allowed() || mbuttons || pop.kind != P_NONE || dk.hide == DOCK_HIDE_NEVER) return;
        dock_now(&dquery);
        const struct dock_rect *b = &dquery.plan.box;
        bool edge = dk.edge == DOCK_BOTTOM ? my >= GUI_H - 1 && mx >= b->x && mx < b->x + b->w
                  : (dk.edge == DOCK_LEFT ? mx <= 0 : mx >= GUI_W - 1) && my >= b->y && my < b->y + b->h;
        if (edge) { dk.revealed = true; dk.box = *b; scene_dirty = true; }     /* before the next frame */
        return;
    }
    static int last = -1;
    if (last < 0 && !on_dock(mx, my)) return;
    dock_state(&dquery);
    int now = dquery.hot;
    if (now == last) return;
    last = now;
    dock_damage(dk.area);                                   /* the old name goes */
    dock_damage(dock_rect_of(dquery.plan.box));
    struct dock_rect l = dockview_label(&dquery);
    if (l.w) dock_damage(dock_rect_of(l));
}

static void draw_dock(struct gfx_surface *s)
{
    if (dk.area.x1 > dk.area.x0) dockview_draw(s, &dview);
}

/* ---- the shared folders (P_SHARE, docs/network/sharing.md) ---- */
#define SHARE_MENU_W    232
#define SHARE_RECENT_S  120         /* a visitor this recent counts as connected (the Sharing page says the same) */

static void share_items(struct ditem *d, int *n, int max)
{
    static struct c3_share_view view;               /* too large for the stack; under the display server's lock */
    struct user me;
    if (!session_user || session_user(&me)) return;
    share_snapshot(me.uid, &view);
    item(d, n, max, "Shared folders", ACT_NONE, NULL, NULL);
    d[*n - 1].disabled = 1;
    for (int i = 0; i < view.count && *n < max - 3; i++) {
        const char *slash = strrchr(view.share[i].path, '/');
        item(d, n, max, slash ? slash + 1 : view.share[i].path, ACT_SHARE_PREFS, NULL, NULL);
        int used = 0;
        for (int k = 0; k < C3_SHARE_VISITORS; k++)
            used += view.visitor[k].addr && view.visitor[k].seconds_ago < SHARE_RECENT_S &&
                    !strcmp(view.visitor[k].name, view.share[i].name);
        if (used) ksnprintf(d[*n - 1].key, sizeof(d[0].key), "%d connected", used);
    }
    item(d, n, max, NULL, 0, NULL, NULL);
    item(d, n, max, "Stop all sharing", ACT_SHARE_STOP, NULL, NULL);
    item(d, n, max, "Sharing settings...", ACT_SHARE_PREFS, NULL, NULL);
}

/* The rows of the open menu and the corner it hangs from. The "All apps" view has no rows. */
static bool app_has_chip(const struct win *w);

/* A row that only says something */
static void info_row(struct ditem *d, int *n, int max, const char *label, const char *key)
{
    if (*n >= max) return;
    struct ditem *it = &d[(*n)++];
    strlcpy(it->label, label, sizeof(it->label));
    strlcpy(it->key, key, sizeof(it->key));
    it->info = 1;
}

/* A list of count rows of which only rows fit, scrolled by pop.scroll (the wheel and the arrows): the row above
 * says how many are out of sight before it, list_end() the row below. at: the row to bring into sight as the list
 * opens. Returns how many rows to show, from pop.scroll on. */
static int list_begin(struct ditem *d, int *n, int max, int count, int rows, int at)
{
    if (count <= rows) rows = count;
    pop.scroll_max = count - rows;
    if (pop.scroll < 0) pop.scroll = at - rows + 1;                 /* just opened */
    if (pop.scroll > pop.scroll_max) pop.scroll = pop.scroll_max;
    if (pop.scroll < 0) pop.scroll = 0;
    if (pop.scroll_max) {
        char more[32];
        ksnprintf(more, sizeof(more), "%d more above", pop.scroll);
        info_row(d, n, max, pop.scroll ? more : "", "");
    }
    return rows;
}

static void list_end(struct ditem *d, int *n, int max)
{
    if (!pop.scroll_max) return;
    char more[32];
    ksnprintf(more, sizeof(more), "%d more below", pop.scroll_max - pop.scroll);
    info_row(d, n, max, pop.scroll < pop.scroll_max ? more : "", "");
}

/* A row for every window of the app: the active one checked, a minimised one with a dash in the dock's list.
 * More than WINLIST_ROWS of them, or than the menu has room for, scroll (list_begin). */
static void window_rows(struct ditem *d, int *n, int max, const char *app)
{
    struct win *f = by_id(focus_id);
    int active = f ? base_of(f)->id : -1;
    int count = 0, at = 0;
    for (const struct win *w = app_next(app, NULL); w; w = app_next(app, w), count++)
        if (w->id == active) at = count;
    int room = max - *n - 5;                    /* the two rows that count, and up to three below the list */
    int rows = list_begin(d, n, max, count, room < WINLIST_ROWS ? room : WINLIST_ROWS, at);   /* the active one */
    const struct win *w = app_next(app, NULL);
    for (int i = 0; w && i < pop.scroll; i++) w = app_next(app, w);
    for (int i = 0; w && i < rows && *n < max; i++, w = app_next(app, w)) {
        struct ditem *it = &d[(*n)++];
        strlcpy(it->label, w->title, sizeof(it->label));
        it->win = w->id;
        it->action = ACT_WINDOW;
        it->mark = w->minimized ? MARK_MINIMIZED : w->id == active ? MARK_ACTIVE : MARK_NONE;
        it->check = it->mark == MARK_ACTIVE ? APPMENU_CHECKED : APPMENU_UNCHECKED;
    }
    list_end(d, n, max);
}

/* The apps behind "+N" (dquery, as dock_now left it): as many rows as the screen holds, the rest scroll */
static void more_rows(struct ditem *d, int *n, int max)
{
    int first = dquery.plan.first_hidden, count = dquery.napps - first;
    /* a popup of the dock stands on a bottom dock's box and reaches up to the bar */
    int tall = (dk.edge == DOCK_BOTTOM ? dquery.plan.box.y + 1 : GUI_H) - PANEL_H;
    int fit = (tall - 2 * (UI_DS_BORDER + UI_DS_MENU_PAD_Y)) / UI_DS_START_ROW_H;
    if (fit > max - *n) fit = max - *n;
    int rows = list_begin(d, n, max, count, count <= fit ? count : fit - 2, 0);    /* 2: the rows that count */
    for (int i = first + pop.scroll; rows > 0 && *n < max; i++, rows--) {
        struct ditem *it = &d[(*n)++];
        strlcpy(it->label, dquery.app[i].name, sizeof(it->label));
        it->app = dquery.app[i].id;
        it->app_icon = dquery.app[i].icon;
        it->action = ACT_MORE_APP;
        it->win = i;                                        /* the app's place in the dock */
    }
    list_end(d, n, max);
}

/* The shortcut shown at the end of the row added last */
static void set_key(struct ditem *d, int n, const char *key)
{
    if (n) strlcpy(d[n - 1].key, key, sizeof(d[0].key));
}

static void set_hotkey(struct ditem *d, int n, enum hotkey k)
{
    if (n) hotkey_label(k, d[n - 1].key, sizeof(d[0].key));
}

/* May Leader+N open another window of the app? Where its menu in the dock has "New window", unless the app has a
 * Ctrl+N of its own in its menus: then the key stays the app's. */
static bool offers_new_window(const char *id, const struct win *w)
{
    struct app_info a;
    app_info(id, w, &a);
    if (!a.installed || single_window(id)) return false;
    for (int i = 0; w && i < w->menu.nitems; i++)
        if (!strcmp(w->menu.items[i].key, "Ctrl+N")) return false;
    return true;
}

/* A menu of the top bar: the app's own items, then what the system gives every window */
/* A window with tabs in its title bar whose File menu says "Close tab" on Leader+W: the key is then the app's,
 * and Leader+Shift+W closes the window */
static bool closes_tabs(const struct win *w)
{
    for (int m = 0; w && w->flags & WIN_F_TITLE_TABS && m < w->menu.nmenus; m++)
        for (int i = 0; !strcmp(w->menu.menus[m].title, "File") && i < w->menu.menus[m].count; i++) {
            const struct appmenu_item *it = &w->menu.items[w->menu.menus[m].first + i];
            if (!strcmp(it->label, "Close tab") && !strcmp(it->key, "Leader+W")) return true;
        }
    return false;
}

static void bar_menu_rows(struct ditem *d, int *n, int max, const struct bar_layout *b, int idx)
{
    const struct win *w = b->win;
    int type = b->menu[idx].type, src = b->menu[idx].src;
    for (int i = 0; src >= 0 && type != BAR_HELP && i < w->menu.menus[src].count && *n < max; i++) {
        const struct appmenu_item *it = &w->menu.items[w->menu.menus[src].first + i];
        struct ditem *r = &d[(*n)++];
        strlcpy(r->label, it->label, sizeof(r->label));
        strlcpy(r->key, it->key, sizeof(r->key));
        r->sep = it->sep; r->disabled = it->disabled; r->check = it->check;
        r->action = ACT_APP + it->index;
    }
    if (type == BAR_FILE && !is_bottom(w)) {
        if (*n) item(d, n, max, NULL, 0, NULL, NULL);
        item(d, n, max, "Close window", ACT_CLOSE_WIN, NULL, NULL);
        if (closes_tabs(w)) set_key(d, *n, "Leader+Shift+W");
        else set_hotkey(d, *n, HOTKEY_CLOSE);
        item(d, n, max, "Quit", ACT_QUIT, NULL, NULL);
        set_hotkey(d, *n, HOTKEY_QUIT);
    } else if (type == BAR_WINDOW) {
        if (*n) item(d, n, max, NULL, 0, NULL, NULL);
        item(d, n, max, "Minimise", ACT_MINIMISE, NULL, NULL);
        if (*n) d[*n - 1].disabled = !app_has_chip(w);
        set_hotkey(d, *n, HOTKEY_MINIMIZE);
        item(d, n, max, "Maximise", ACT_MAXIMISE, NULL, NULL);
        if (*n) { d[*n - 1].disabled = !w->resizable; d[*n - 1].check = w->maxed ? APPMENU_CHECKED : APPMENU_UNCHECKED; }
        set_hotkey(d, *n, HOTKEY_MAXIMIZE);
        item(d, n, max, NULL, 0, NULL, NULL);
        window_rows(d, n, max, app_of(w));
    } else if (type == BAR_HELP) {
        struct app_info a;
        app_info(app_of(w), w, &a);
        char label[48];
        ksnprintf(label, sizeof(label), "About %s", a.name);
        item(d, n, max, "Keyboard shortcuts", ACT_KEYS, NULL, NULL);
        item(d, n, max, label, ACT_ABOUT_APP, NULL, NULL);
    }
}

/* "Keyboard shortcuts": the system's, then those of the app's menus */
static void key_rows(struct ditem *d, int *n, int max, const struct win *w)
{
    info_row(d, n, max, "Open the menus", "F10");
    info_row(d, n, max, "Apps in the dock", "Leader+1..9");
    char lock_key[16];
    hotkey_label(HOTKEY_LOCK, lock_key, sizeof(lock_key));
    info_row(d, n, max, "Lock the screen", lock_key);
    bool first = true;
    for (int i = 0; i < w->menu.nitems; i++) {
        const struct appmenu_item *it = &w->menu.items[i];
        if (!it->key[0] || it->sep) continue;
        if (first) item(d, n, max, NULL, 0, NULL, NULL);
        first = false;
        info_row(d, n, max, it->label, it->key);
    }
}

/* The right click menu of an app in the dock */
static void dock_menu_rows(struct ditem *d, int *n, int max, const char *id)
{
    struct win *oldest;
    int count = app_windows(id, &oldest);
    struct app_info a;
    app_info(id, oldest, &a);
    const struct win *f = by_id(focus_id);
    if (f) f = base_of((struct win *)f);
    bool focused = f && !is_bottom(f) && !strcmp(app_of(f), id);    /* the app the Leader keys act on */
    if (a.installed && !single_window(id)) {
        item(d, n, max, "New window", ACT_NEW_WINDOW, NULL, NULL);
        if (focused && offers_new_window(id, f)) set_hotkey(d, *n, HOTKEY_NEW_WINDOW);
    }
    if (count) {
        if (*n) item(d, n, max, NULL, 0, NULL, NULL);
        window_rows(d, n, max, id);
    }
    bool kept = dock_ids_find(dk.kept, dk.nkept, id) >= 0;
    if (*n && (kept || a.installed || count)) item(d, n, max, NULL, 0, NULL, NULL);
    if (kept) item(d, n, max, "Remove from dock", ACT_UNKEEP, NULL, NULL);
    else if (a.installed) item(d, n, max, "Keep in dock", ACT_KEEP, NULL, NULL);
    if (count) {
        item(d, n, max, "Quit", ACT_DOCK_QUIT, NULL, NULL);
        if (focused) set_hotkey(d, *n, HOTKEY_QUIT);
    }
}

static int build_popup(struct ditem *d, int max, int *px, int *py)
{
    int n = 0;
    memset(d, 0, sizeof(*d) * (size_t)max);
    *px = 0; *py = PANEL_H;
    pop.scroll_max = 0;                 /* window_rows() says when there is a list to scroll */
    if (pop.kind == P_START) {
        struct menu_app a;
        for (int i = 0; n < max - START_FIXED && app_at(i, &a); i++)
            if (start_shown(i, &a, false)) {
                item(d, &n, max, a.label, ACT_START + i, NULL, a.cmd);
                d[n - 1].app_icon = a.icon;
            }
        item(d, &n, max, "All apps", ACT_ALLAPPS, "apps", NULL);
        item(d, &n, max, NULL, 0, NULL, NULL);
        item(d, &n, max, "About This Computer", ACT_ABOUT, "info", NULL);
        item(d, &n, max, "System Settings", ACT_PREFS, NULL, "prefs");
        d[n - 1].app_icon = appicon_builtin("prefs");
        if (have_session()) {
            item(d, &n, max, NULL, 0, NULL, NULL);
            item(d, &n, max, "Lock", ACT_LOCK, "lock", NULL);
            item(d, &n, max, "Log out", ACT_LOGOUT, "out", NULL);
        }
        item(d, &n, max, NULL, 0, NULL, NULL);
        item(d, &n, max, "Restart", ACT_RESTART, "fwd", NULL);
        item(d, &n, max, "Shut down", ACT_SHUTDOWN, "power", NULL);
    } else if (pop.kind == P_POWER) {
        item(d, &n, max, "Restart", ACT_RESTART, "fwd", NULL);
        item(d, &n, max, "Shut down", ACT_SHUTDOWN, "power", NULL);
        *px = GUI_W;                                            /* popup_geometry keeps it on the screen */
    } else if (pop.kind == P_WINLIST) {
        window_rows(d, &n, max, pop.app);
    } else if (pop.kind == P_DOCKMENU) {
        dock_menu_rows(d, &n, max, pop.app);
    } else if (pop.kind == P_MORE) {
        dock_now(&dquery);
        more_rows(d, &n, max);
    } else if (pop.kind == P_PRIVACY) {
        privacy_items(d, &n, max);
        *px = pop.idx;
    } else if (pop.kind == P_SHARE) {
        share_items(d, &n, max);
        *px = pop.idx;
    } else if (pop.kind == P_WINMENU || pop.kind == P_ABOUT || pop.kind == P_KEYS) {
        struct bar_layout b;
        bar_layout(&b);
        if (b.win && b.win->id == pop.win_id && pop.idx < b.nmenus) {
            if (pop.kind == P_WINMENU) bar_menu_rows(d, &n, max, &b, pop.idx);
            else if (pop.kind == P_KEYS) key_rows(d, &n, max, b.win);
            else {
                struct app_info a;
                app_info(app_of(b.win), b.win, &a);
                char id[48];
                ksnprintf(id, sizeof(id), "App id: %s", app_of(b.win));
                info_row(d, &n, max, a.name, "");
                if (about_version[0]) info_row(d, &n, max, about_version, "");
                info_row(d, &n, max, id, "");
                info_row(d, &n, max, "MeoOS", "");
            }
            *px = b.menu[pop.idx].x;
        }
    }
    return n;
}

#define MENU_SEP_H   (2 * UI_DS_MENU_PAD_Y + UI_DS_BORDER)             /* a separator with its margins */
#define MENU_PAD_X   (UI_DS_BORDER + UI_DS_SP4)                        /* from the edge of a menu to its content */
#define START_HEAD   (UI_DS_SP4 + UI_DS_CTRL_H + UI_DS_SP2)            /* the search field, 8 above and 4 below */
#define APPS_COLS    4

/* rows_y: the top of the first row (or of the grid); row_h: the height of a row */
struct pop_geo { int x, y, w, h, rows_y, row_h; };

/* ---- quick controls: the panel under the last cell of the bar (docs/ui/design-system.md, "Quick controls") ----
 * Toggle tiles in two columns, a separator, then the user and a row of icon buttons. Only what works is
 * there: a tile or button whose feature is not in the image is left out. */
enum { QK_WIRED, QK_WIFI, QK_DARK, QK_QUIET, QK_TILES,                  /* tiles, in the order they are laid out */
       QK_PREFS = QK_TILES, QK_LOCK, QK_LOGOUT, QK_POWER, QK_COUNT };
struct qitem { int id, x, y, w, h; };
#define QUICK_COL_GAP UI_DS_CTRL_GAP                            /* between two tiles, both ways */

static char quick_user[USER_NAME_MAX];                          /* the name the panel shows */

/* Is the tile there? Wi-Fi only with an adapter */
static bool quick_tile(int id) { return id != QK_WIFI || wifi_gui_present(); }

static int quick_tile_rows(void)
{
    int n = 0;
    for (int i = 0; i < QK_TILES; i++) n += quick_tile(i);
    return (n + 1) / 2;
}

/* Open the panel. The user's name is looked up here, once: it is read from the user table on disk. */
static void quick_open(void)
{
    struct user u;
    u.name[0] = 0;
    if (!session_user || session_user(&u) != 0) user_by_uid(current_task->uid, &u);
#ifdef DESIGN_SAMPLE
    strlcpy(u.name, "meo", sizeof(u.name));
#endif
    strlcpy(quick_user, u.name, sizeof(quick_user));
    pop.kind = P_QUICK;
}

/* The places of the tiles and buttons of the panel at g; returns how many */
static int quick_layout(const struct pop_geo *g, struct qitem *q)
{
    int n = 0, in = g->x + UI_DS_BORDER + UI_DS_QUICK_PAD, inner = g->w - 2 * (UI_DS_BORDER + UI_DS_QUICK_PAD);
    int tw = (inner - QUICK_COL_GAP) / 2;
    for (int i = 0; i < QK_TILES; i++)
        if (quick_tile(i))
            q[n] = (struct qitem){ i, in + n % 2 * (tw + QUICK_COL_GAP), g->rows_y + n / 2 * (UI_DS_QUICK_TILE_H + QUICK_COL_GAP),
                                   tw, UI_DS_QUICK_TILE_H }, n++;
    int by = g->y + g->h - UI_DS_BORDER - UI_DS_QUICK_PAD - UI_DS_CTRL_H, bx = in + inner;
    for (int id = QK_POWER; id >= QK_PREFS; id--) {             /* buttons from the right */
        if ((id == QK_LOCK || id == QK_LOGOUT) && !have_session()) continue;
        bx -= UI_DS_ICON_BTN_W;
        q[n++] = (struct qitem){ id, bx, by, UI_DS_ICON_BTN_W, UI_DS_CTRL_H };
        bx -= UI_DS_CTRL_GAP;
    }
    return n;
}

static int quick_at(const struct pop_geo *g, int x, int y)
{
    struct qitem q[QK_COUNT];
    int n = quick_layout(g, q);
    for (int i = 0; i < n; i++)
        if (x >= q[i].x && x < q[i].x + q[i].w && y >= q[i].y && y < q[i].y + q[i].h) return q[i].id;
    return -1;
}

/* A click on a tile or button. Returns true if the panel closes. */
static bool quick_activate(int id)
{
    switch (id) {
    case QK_WIRED:  win_launch("prefs network"); return true;
    case QK_WIFI:   wifi_switch(); return false;
    case QK_DARK:   setting_set_int("ui.dark", !dark); return false;
    case QK_QUIET:  setting_set_int(NOTIFY_DND_KEY, !setting_get_int(NOTIFY_DND_KEY, 0)); return false;
    case QK_PREFS:  win_launch("prefs"); return true;
    case QK_LOCK:   if (session_lock) session_lock(); return true;
    case QK_LOGOUT: if (session_logout && input_may(INPUT_ACT_LOGOUT)) ending_request(WIN_CLOSE_SIGN_OUT); return true;
    case QK_POWER:  pop.kind = P_POWER; return false;           /* the power menu takes the panel's place */
    }
    return false;
}

static void draw_quick(struct gfx_surface *s, const struct pop_geo *g, int hot)
{
    static const char *const icons[QK_COUNT] = { "net", "wifi", "moon", "bell", "gear", "lock", "out", "power" };
    static const char *const names[QK_TILES] = { "Wired", "Wi-Fi", "Dark mode", "Quiet" };
    struct qitem q[QK_COUNT];
    int n = quick_layout(g, q), in = g->x + UI_DS_BORDER + UI_DS_QUICK_PAD;
    int fh = gfx_font_height(GFX_BODY), fhs = gfx_font_height(GFX_SMALL);
    char netif[NET_NAME_LEN] = "no net";
    if (net_online()) net_status_name(netif);              /* one word each, no lock (netinfo.h) */
    const char *net = netif;
#ifdef DESIGN_SAMPLE
    net = "eth0";
#endif
    for (int i = 0; i < n; i++) {
        const struct qitem *t = &q[i];
        if (t->id >= QK_TILES) {                                /* icon button */
            gfx_rrect(s, t->x, t->y, t->w, t->h, UI_DS_RADIUS, t->id == hot ? DS(HOVER) : DS(SURFACE));
            gfx_rrect_border(s, t->x, t->y, t->w, t->h, UI_DS_RADIUS, UI_DS_BORDER, DS(LINE));
            icon10(s, icons[t->id], t->x + (t->w - ICON10) / 2, t->y + (t->h - ICON10) / 2, DS(TEXT));
            continue;
        }
        bool wired = strcmp(net, "no net") != 0;
        char wifi[33];
        bool on = t->id == QK_WIRED ? wired : t->id == QK_WIFI ? wifi_tile_state(wifi, sizeof(wifi))
                : (t->id == QK_DARK ? dark : setting_get_int(NOTIFY_DND_KEY, 0) != 0);
        const char *state = t->id == QK_WIRED && wired ? net : t->id == QK_WIFI ? wifi : (on ? "On" : "Off");
        uint32_t fg = on ? DS(ON_ACCENT) : DS(TEXT);
        gfx_rrect(s, t->x, t->y, t->w, t->h, UI_DS_RADIUS, on ? UI_DS_PINK : DS(SURFACE));
        if (!on) gfx_rrect_border(s, t->x, t->y, t->w, t->h, UI_DS_RADIUS, UI_DS_BORDER, DS(LINE));
        int tx = t->x + MENU_PAD_X + ICON12 + UI_DS_SP4, ty = t->y + (t->h - 2 * UI_DS_QUICK_LINE) / 2;
        icon12(s, icons[t->id], t->x + MENU_PAD_X, t->y + (t->h - ICON12) / 2, fg);
        gfx_clip(s, t->x, t->y, t->w - MENU_PAD_X, t->h);
        gfx_text(s, GFX_BODY, tx, ty + (UI_DS_QUICK_LINE - fh) / 2, names[t->id], fg);
        gfx_text(s, GFX_SMALL, tx, ty + UI_DS_QUICK_LINE + (UI_DS_QUICK_LINE - fhs) / 2, state, on ? DS(ON_ACCENT) : DS(DIM));
        gfx_clip_reset(s);
    }
    /* separator, then the user: a 16 px tile with the logo, and the name */
    int by = g->y + g->h - UI_DS_BORDER - UI_DS_QUICK_PAD - UI_DS_CTRL_H;
    gfx_fill(s, in, by - UI_DS_QUICK_GAP - UI_DS_BORDER, g->w - 2 * (UI_DS_BORDER + UI_DS_QUICK_PAD), UI_DS_BORDER, DS(LINE));
    int uy = by + (UI_DS_CTRL_H - UI_DS_ICON_TILE) / 2;
    gfx_fill(s, in, uy, UI_DS_ICON_TILE, UI_DS_ICON_TILE, UI_DS_PINK);
    icon10(s, "logo", in + (UI_DS_ICON_TILE - ICON10) / 2, uy + (UI_DS_ICON_TILE - ICON10) / 2, DS(ON_ACCENT));
    gfx_text(s, GFX_BODY, in + UI_DS_ICON_TILE + UI_DS_SP4, by + (UI_DS_CTRL_H - fh) / 2, quick_user, DS(TEXT));
}

/* The room in front of the labels of a menu with items that can be checked, 0 for another menu */
static int check_slot(const struct ditem *d, int n)
{
    for (int i = 0; i < n; i++)
        if (d[i].check != APPMENU_NO_CHECK) return WINLIST_MARK_W + WINLIST_GAP;
    return 0;
}

/* The design draws the File, Edit and Window menus wider than the others */
static bool wide_menu(int idx)
{
    struct bar_layout b;
    bar_layout(&b);
    int type = idx < b.nmenus ? b.menu[idx].type : BAR_OWN;
    return type == BAR_FILE || type == BAR_EDIT || type == BAR_WINDOW;
}

/* The shortcut at the end of a menu row; with the Leader key it starts with the paw (appmenu_leader_text) */
#define PAW_GAP 2
static int keys_width(const char *key)
{
    const char *rest = appmenu_leader_text(key);
    return rest ? ICON12 + PAW_GAP + gfx_text_width(GFX_SMALL, rest) : gfx_text_width(GFX_SMALL, key);
}

static void draw_keys(struct gfx_surface *s, const char *key, int x, int y, int row_h, uint32_t color)
{
    const char *rest = appmenu_leader_text(key);
    if (rest) {
        icon12(s, "leader", x, y + (row_h - ICON12) / 2, color);
        x += ICON12 + PAW_GAP;
    }
    gfx_text(s, GFX_SMALL, x, y + (row_h - gfx_font_height(GFX_SMALL)) / 2, rest ? rest : key, color);
}

static void popup_geometry(const struct ditem *d, int n, int px, int py, struct pop_geo *g)
{
    bool start = pop.kind == P_START || pop.kind == P_APPS;
    bool of_dock = pop.kind == P_WINLIST || pop.kind == P_DOCKMENU || pop.kind == P_MORE;
    g->x = px; g->y = py;
    g->row_h = start || pop.kind == P_POWER || pop.kind == P_MORE ? UI_DS_START_ROW_H : UI_DS_MENU_ROW_H;
    /* the window list hangs from the bar with no line at the top, so its rows start right after the padding */
    g->rows_y = py + (start ? START_HEAD : pop.kind == P_PRIVACY || pop.kind == P_SHARE ? UI_DS_MENU_PAD_Y
                      : UI_DS_BORDER + UI_DS_MENU_PAD_Y);
    int content = 0;
    if (pop.kind == P_QUICK) {                                  /* tiles, separator, the row of the user */
        g->x = GUI_W; g->w = UI_DS_QUICK_W;
        g->rows_y = py + UI_DS_QUICK_PAD;
        content = quick_tile_rows() * (UI_DS_QUICK_TILE_H + QUICK_COL_GAP) - QUICK_COL_GAP + 2 * UI_DS_QUICK_GAP + UI_DS_BORDER
                  + UI_DS_CTRL_H + UI_DS_QUICK_PAD - UI_DS_MENU_PAD_Y;
    } else if (pop.kind == P_APPS) {
        int apps = 0;
        struct menu_app a;
        for (int i = 0; app_at(i, &a); i++) if (start_shown(i, &a, true)) apps++;
        int rows = apps ? (apps + APPS_COLS - 1) / APPS_COLS : 1;
        g->w = UI_DS_APPS_W;
        content = rows * UI_DS_APPS_CELL + (rows - 1) * UI_DS_APPS_GAP + UI_DS_SP4 - UI_DS_MENU_PAD_Y;
    } else if (pop.kind == P_PRIVACY) {
        g->w = UI_DS_PRIVACY_W;
        g->row_h = UI_DS_ROW_H;
        content = n * g->row_h;
    } else if (pop.kind == P_WINLIST) {
        g->w = WINLIST_MIN_W;
        for (int i = 0; i < n; i++) {
            int need = gfx_text_width(GFX_BODY, d[i].label) + WINLIST_EXTRA_W;
            if (need > g->w) g->w = need < WINLIST_MAX_W ? need : WINLIST_MAX_W;
            content += g->row_h;
        }
    } else {
        g->w = pop.kind == P_START || pop.kind == P_POWER ? UI_DS_START_W : pop.kind == P_SHARE ? SHARE_MENU_W : pop.kind == P_DOCKMENU ? 200
             : pop.kind == P_MORE ? 160 : pop.kind == P_WINMENU && wide_menu(pop.idx) ? 200 : UI_DS_MENU_W;
        int slot = check_slot(d, n) + (pop.kind == P_MORE ? UI_DS_ICON_TILE + UI_DS_SP4 : 0);
        for (int i = 0; i < n; i++) {
            int need = 2 * MENU_PAD_X + slot + gfx_text_width(GFX_BODY, d[i].label) + (d[i].key[0] ? keys_width(d[i].key) + UI_DS_SP6 : 0);
            if (need > g->w && pop.kind != P_START && pop.kind != P_POWER) g->w = need < WINLIST_MAX_W ? need : WINLIST_MAX_W;
            content += d[i].sep ? MENU_SEP_H : g->row_h;
        }
    }
    g->h = g->rows_y - py + content + UI_DS_MENU_PAD_Y + UI_DS_BORDER;
    if (pop.kind == P_SOUND) {                                  /* its right edge on the speaker's */
        struct bar_layout b;
        bar_layout(&b);
        g->w = SOUND_POPUP_W;
        g->x = b.snd_x + CELL - g->w;
        g->h = sound_popup_height();
    }
    if (pop.kind == P_BATTERY) {                                /* its right edge on the battery block's */
        struct bar_layout b;
        bar_layout(&b);
        g->w = BATTERY_POPUP_W;
        g->x = b.bat_x + b.bat_w - g->w;
        g->h = battery_popup_height();
    }
    if (pop.kind == P_WIFI) {                                   /* its right edge on the Wi-Fi cell's */
        struct bar_layout b;
        bar_layout(&b);
        g->w = WIFI_POPUP_W;
        g->x = b.wifi_x + CELL - g->w;
        g->h = wifi_popup_height();
    }
    if (pop.kind == P_BT) {                                     /* its right edge on the gap after the cell */
        struct bar_layout b;
        bar_layout(&b);
        g->w = BT_POPUP_W;
        g->x = b.bt_x + CELL + UI_BLOCK_GAP + UI_DS_BORDER - g->w;
        g->h = bt_popup_height();
    }
    if (of_dock) {                                              /* beside its cell, on the dock's free side */
        dock_now(&dquery);
        int at = pop.kind == P_MORE ? -1 : dock_cell_of(&dquery, pop.app);
        for (int i = 0; at < 0 && i < dquery.plan.ncells; i++)
            if (dquery.plan.cell[i].kind == DOCK_MORE || i == dquery.plan.ncells - 1) at = i;
        const struct dock_rect *c = &dquery.plan.cell[at].r, *box = &dquery.plan.box;
        int x = dk.edge == DOCK_BOTTOM ? (pop.kind == P_MORE ? c->x + c->w - g->w : c->x)
              : dk.edge == DOCK_LEFT ? box->x + box->w - 1 : box->x - g->w + 1;
        int y = dk.edge == DOCK_BOTTOM ? box->y - g->h + 1 : c->y;
        if (y + g->h > GUI_H) y = GUI_H - g->h;
        if (y < PANEL_H) y = PANEL_H;
        g->rows_y += y - g->y;
        g->x = x; g->y = y;
    }
    if (g->x + g->w > GUI_W) g->x = GUI_W - g->w;
    if (g->x < 0) g->x = 0;
}

/* Cell k of the "All apps" grid */
static void apps_cell(const struct pop_geo *g, int k, int *x, int *y)
{
    *x = g->x + MENU_PAD_X + k % APPS_COLS * (UI_DS_APPS_CELL_W + UI_DS_APPS_GAP);
    *y = g->rows_y + k / APPS_COLS * (UI_DS_APPS_CELL + UI_DS_APPS_GAP);
}

/* What is at (x, y) in the open popup: the index of a row, in the "All apps" view the index of an app in
 * start_apps or HOT_BACK; -1 for nothing that can be chosen. */
static int popup_at(const struct ditem *d, int n, const struct pop_geo *g, int x, int y)
{
    if (x < g->x || x >= g->x + g->w || y < g->y || y >= g->y + g->h) return -1;
    if (pop.kind == P_QUICK) return quick_at(g, x, y);
    if (pop.kind == P_SOUND) return sound_popup_at(g->x, g->y, x, y);
    if (pop.kind == P_BATTERY) return -1;
    if (pop.kind == P_WIFI) return wifi_popup_at(g->x, g->y, x, y);
    if (pop.kind == P_BT) return bt_popup_at(g->x, g->y, x, y);
    if (pop.kind == P_APPS) {
        int bx = g->x + MENU_PAD_X, by = g->y + UI_DS_SP4;
        if (x >= bx && x < bx + UI_DS_ICON_BTN_W && y >= by && y < by + UI_DS_CTRL_H) return HOT_BACK;
        struct menu_app a;
        for (int i = 0, k = 0; app_at(i, &a); i++) {
            if (!start_shown(i, &a, true)) continue;
            int cx, cy;
            apps_cell(g, k++, &cx, &cy);
            if (x >= cx && x < cx + UI_DS_APPS_CELL_W && y >= cy && y < cy + UI_DS_APPS_CELL) return i;
        }
        return -1;
    }
    int yy = g->rows_y;
    for (int i = 0; i < n; i++) {
        int h = d[i].sep ? MENU_SEP_H : g->row_h;
        if (y >= yy && y < yy + h) return d[i].sep || d[i].disabled || d[i].info ? -1 : i;
        yy += h;
    }
    return -1;
}

/* The open popup's place (g->w is 0 when there is none) and what the pointer is on in it */
static int popup_probe(struct pop_geo *g)
{
    struct ditem d[POPUP_ROWS];
    int px, py;
    memset(g, 0, sizeof(*g));
    if (pop.kind == P_NONE) return -1;
    int n = build_popup(d, POPUP_ROWS, &px, &py);
    if (!n && pop.kind != P_APPS && pop.kind != P_QUICK && pop.kind != P_SOUND && pop.kind != P_WIFI && pop.kind != P_BT && pop.kind != P_BATTERY) return -1;
    popup_geometry(d, n, px, py, g);
    return popup_at(d, n, g, mx, my);
}

/* The search field of the start menu: what was typed, or its placeholder */
static void draw_search(struct gfx_surface *s, int x, int y, int w)
{
    int ty = y + (UI_DS_CTRL_H - gfx_font_height(GFX_SMALL) + 1) / 2, tx = x + MENU_PAD_X;
    gfx_rrect(s, x, y, w, UI_DS_CTRL_H, UI_DS_RADIUS, DS(BG));
    gfx_rrect_border(s, x, y, w, UI_DS_CTRL_H, UI_DS_RADIUS, UI_DS_BORDER, DS(LINE));
    if (!start_qn) { gfx_text(s, GFX_SMALL, tx, ty, "Search apps", DS(DIM)); return; }
    gfx_text(s, GFX_SMALL, tx, ty, start_q, DS(TEXT));
    gfx_fill(s, tx + gfx_text_width(GFX_SMALL, start_q), y + UI_DS_SP2, UI_DS_CARET_W, UI_DS_CTRL_H - 2 * UI_DS_SP2, DS(TEXT));
}

/* The "All apps" view: back button, search field, a grid of 32 px app icons with their names */
static void draw_apps(struct gfx_surface *s, const struct pop_geo *g, int hot)
{
    int bx = g->x + MENU_PAD_X, by = g->y + UI_DS_SP4, fx = bx + UI_DS_ICON_BTN_W + UI_DS_CTRL_GAP;
    gfx_rrect(s, bx, by, UI_DS_ICON_BTN_W, UI_DS_CTRL_H, UI_DS_RADIUS, hot == HOT_BACK ? DS(HOVER) : DS(SURFACE));
    gfx_rrect_border(s, bx, by, UI_DS_ICON_BTN_W, UI_DS_CTRL_H, UI_DS_RADIUS, UI_DS_BORDER, DS(LINE));
    icon10(s, "back", bx + (UI_DS_ICON_BTN_W - ICON10) / 2, by + (UI_DS_CTRL_H - ICON10) / 2, DS(TEXT));
    draw_search(s, fx, by, g->x + g->w - MENU_PAD_X - fx);
    struct menu_app a;
    for (int i = 0, k = 0; app_at(i, &a); i++) {
        if (!start_shown(i, &a, true)) continue;
        int cx, cy;
        apps_cell(g, k++, &cx, &cy);
        if (i == hot) gfx_fill(s, cx, cy, UI_DS_APPS_CELL_W, UI_DS_APPS_CELL, DS(HOVER));
        appicon_draw(s, cx + (UI_DS_APPS_CELL_W - UI_DS_APPS_ICON) / 2, cy + UI_DS_APPS_ICON_Y, UI_DS_APPS_ICON,
                     a.icon, APPICON_BYTES, a.cmd, a.label);
        int tw = gfx_text_width(GFX_SMALL, a.label);
        gfx_clip(s, cx, cy, UI_DS_APPS_CELL_W, UI_DS_APPS_CELL);
        gfx_text(s, GFX_SMALL, cx + (tw < UI_DS_APPS_CELL_W ? (UI_DS_APPS_CELL_W - tw) / 2 : 0), cy + UI_DS_APPS_LABEL_Y,
                 a.label, DS(TEXT));
        gfx_clip_reset(s);
    }
}

/* title, cut to whole characters with "..." if it is wider than w */
static void fit_title(const char *title, int w, char out[52])
{
    strlcpy(out, title, 48);
    if (gfx_text_width(GFX_BODY, out) <= w) return;
    for (int n = (int)strlen(out); n > 0; ) {
        do n--; while (n > 0 && ((uint8_t)out[n] & 0xC0) == 0x80);      /* a whole UTF-8 character less */
        out[n] = 0;
        if (gfx_text_width(GFX_BODY, out) + gfx_text_width(GFX_BODY, "...") <= w) break;
    }
    strlcpy(out + strlen(out), "...", 4);
}

/* One row of the window list: a check for the active window, a dash for a minimized one, and the title */
/* The check mark of a menu, as the toolkit draws it, in the WINLIST_MARK_W square at x, y */
static void draw_tick(struct gfx_surface *s, int x, int y, uint32_t color)
{
    gfx_line(s, x + 1, y + 5, x + 3, y + 7, 1, color);
    gfx_line(s, x + 3, y + 7, x + 7, y + 3, 1, color);
}

static void draw_winlist_row(struct gfx_surface *s, const struct pop_geo *g, int y, const struct ditem *d, uint32_t fg)
{
    int x = g->x + UI_DS_BORDER + WINLIST_PAD, my0 = y + (g->row_h - WINLIST_MARK_W) / 2;
    if (d->mark == MARK_MINIMIZED) gfx_fill(s, x + 2, my0 + WINLIST_MARK_W / 2 - 1, WINLIST_MARK_W - 4, 2, fg);
    if (d->mark == MARK_ACTIVE) draw_tick(s, x, my0, fg);
    char title[52];
    fit_title(d->label, g->w - WINLIST_EXTRA_W, title);
    gfx_text(s, GFX_BODY, x + WINLIST_MARK_W + WINLIST_GAP, y + (g->row_h - gfx_font_height(GFX_BODY)) / 2, title, fg);
}

/* One row of the privacy popup: the app's 16 px icon, its name, and at the right the signs of what it uses */
static void draw_privacy_row(struct gfx_surface *s, const struct pop_geo *g, int y, const struct ditem *d, uint32_t fg)
{
    int x = g->x + UI_DS_BORDER + PRIVACY_PAD, right = g->x + g->w - UI_DS_BORDER - PRIVACY_PAD;
    appicon_draw(s, x, y + (g->row_h - UI_DS_ICON_TILE) / 2, UI_DS_ICON_TILE, d->app_icon ? d->app_icon : appicon_builtin(d->app),
                 APPICON_BYTES, d->app, d->label);
    x += UI_DS_ICON_TILE + PRIVACY_GAP;
    for (int k = PRIV_KINDS - 1; k >= 0; k--)
        if (privacy_rows[d->win].kinds & 1u << k) {
            right -= ICON12;
            icon12(s, privsign_icon(k), right, y + (g->row_h - ICON12) / 2, fg);
            right -= PRIVACY_GAP;
        }
    char title[52];
    fit_title(d->label, right - x, title);
    gfx_text(s, GFX_BODY, x, y + (g->row_h - gfx_font_height(GFX_BODY)) / 2, title, fg);
}

static void draw_popup(void)
{
    if (pop.kind == P_NONE) return;
    struct ditem d[POPUP_ROWS];
    int px, py;
    int n = build_popup(d, POPUP_ROWS, &px, &py);
    if (!n && pop.kind != P_APPS && pop.kind != P_QUICK && pop.kind != P_SOUND && pop.kind != P_WIFI && pop.kind != P_BT && pop.kind != P_BATTERY) { pop.kind = P_NONE; return; }
    struct pop_geo g;
    popup_geometry(d, n, px, py, &g);
    struct gfx_surface *s = &scene;
    bool start = pop.kind == P_START || pop.kind == P_APPS;
    bool hang = pop.kind != P_POWER && pop.kind != P_WINLIST && pop.kind != P_DOCKMENU && pop.kind != P_MORE;  /* under the bar */
    bool rows24 = start || pop.kind == P_POWER;             /* rows of the start menu kind: icon cell, hover fill */
    bool icons = rows24 || pop.kind == P_MORE;
    int hot = pop.sel >= 0 ? pop.sel : popup_at(d, n, &g, mx, my);
    /* a flat box with a 1 px line around it; a popup that hangs from the bar has no line at the top */
    gfx_fill(s, g.x, g.y, g.w, g.h, DS(LINE));
    gfx_fill(s, g.x + UI_DS_BORDER, g.y + (hang ? 0 : UI_DS_BORDER), g.w - 2 * UI_DS_BORDER,
             g.h - (hang ? 1 : 2) * UI_DS_BORDER, DS(BAR_BG));
    if (pop.kind == P_APPS) { draw_apps(s, &g, hot); return; }
    if (pop.kind == P_QUICK) { draw_quick(s, &g, hot); return; }
    if (pop.kind == P_SOUND) { sound_popup_draw(s, g.x, g.y, dark, hot); return; }
    if (pop.kind == P_WIFI) { wifi_popup_draw(s, g.x, g.y, dark, hot); return; }
    if (pop.kind == P_BATTERY) { battery_popup_draw(s, g.x, g.y, dark); return; }
    if (pop.kind == P_BT) { bt_popup_draw(s, g.x, g.y, dark, hot); return; }
    if (start) draw_search(s, g.x + MENU_PAD_X, g.y + UI_DS_SP4, g.w - 2 * MENU_PAD_X);
    /* rows: the start menu marks the row under the pointer with the hover fill, a menu with the accent */
    int yy = g.rows_y, fh = gfx_font_height(GFX_BODY);
    int slot = check_slot(d, n);
    for (int i = 0; i < n; i++) {
        if (d[i].sep) { gfx_fill(s, g.x, yy + UI_DS_MENU_PAD_Y, g.w, UI_DS_BORDER, DS(LINE)); yy += MENU_SEP_H; continue; }
        bool on = i == hot;
        uint32_t fg = d[i].disabled ? DS(DIM) : (on && !rows24 ? DS(ON_ACCENT) : DS(TEXT));
        if (on) gfx_fill(s, g.x + UI_DS_BORDER, yy, g.w - 2 * UI_DS_BORDER, g.row_h, rows24 ? DS(HOVER) : UI_DS_PINK);
        if (pop.kind == P_WINLIST) { draw_winlist_row(s, &g, yy, &d[i], fg); yy += g.row_h; continue; }
        if (pop.kind == P_PRIVACY) { draw_privacy_row(s, &g, yy, &d[i], fg); yy += g.row_h; continue; }
        int tx = g.x + MENU_PAD_X;
        if (icons) {                                            /* a 16 px cell for the icon in front of every row */
            if (d[i].app) appicon_draw(s, tx, yy + (g.row_h - UI_DS_ICON_TILE) / 2, UI_DS_ICON_TILE, d[i].app_icon, APPICON_BYTES, d[i].app, d[i].label);
            else if (d[i].icon) icon12(s, d[i].icon, tx + (UI_DS_ICON_TILE - ICON12) / 2, yy + (g.row_h - ICON12) / 2, fg);
            tx += UI_DS_ICON_TILE + UI_DS_SP4;
        }
        if (d[i].check == APPMENU_CHECKED) draw_tick(s, tx, yy + (g.row_h - WINLIST_MARK_W) / 2, fg);
        gfx_text(s, GFX_BODY, tx + slot, yy + (g.row_h - fh) / 2, d[i].label, fg);
        if (d[i].key[0])
            draw_keys(s, d[i].key, g.x + g.w - MENU_PAD_X - keys_width(d[i].key), yy, g.row_h, on ? DS(ON_ACCENT) : DS(DIM));
        yy += g.row_h;
    }
}

/* ---- windows ---- */
/* Window buttons on the left of the title bar: 0 = close, 1 = minimize, 2 = maximize; -1 = none */
static int tb_button(const struct win *w, int x, int y)
{
    if (!title_h(w)) return -1;
    int cy = w->y + TITLE_H / 2;
    for (int i = 0; i < 3; i++) {
        int cx = w->x + UI_TB_X + UI_TB_DOT / 2 + i * UI_TB_STEP;
        if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= (UI_TB_DOT / 2 + 2) * (UI_TB_DOT / 2 + 2)) return i;
    }
    return -1;
}

static void tabs_apply(struct win *w)
{
    if (w->tabs_w == w->tabs_w_next) return;
    w->tabs_w = w->tabs_w_next;
    if (!w->minimized) damage_in_win(w, 0, 0, w->w, TITLE_H);
}

int win_set_tabs_width(int id, int width)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    int r = w && w->flags & WIN_F_TITLE_TABS ? 0 : -1;
    if (!r) {
        w->tabs_w_next = width < 0 ? 0 : width > GUI_W ? GUI_W : width;
        /* a narrower strip shows less of what the app drew; a wider one waits until the app has drawn it */
        if (w->tabs_w_next < w->tabs_w) tabs_apply(w);
    }
    unlock_and_wake();
    return r;
}

/* How long the screen keeps showing the old content for an app that has not drawn at its new size */
#define STAND_MS 500

/* Give a window a new client size: new pixel buffer, the app is told with WIN_EV_RESIZE. Until the app has
 * presented a frame of that size the screen keeps showing what it showed before (stand), so that a resize
 * never shows an empty or half drawn window. The smallest size holds for a change of size only: new pixels for
 * the size the window has (another interface size) are also given to a tool bar or panel that was made smaller. */
static bool resize_client(struct win *w, int cw, int ch)
{
    if ((cw != w->w || ch != w->h) && (cw < WIN_MIN_W || ch < min_client_h(w))) return false;
    int bs = winscale_of_window(w->flags, ui_pct), bw, bh;
    winscale_client(cw, ch, bs, &bw, &bh);
    size_t bytes = (size_t)bw * bh * 4;
    if (!memory_for(w->app, w->owner, w->owner_serial, w->system_floor, win_cost(bw, bh), win_cost(w->surf.w, w->surf.h)))
        return false;
    uint32_t *px = win_px_alloc(bytes);
    if (!px) return false;
    back_drop(w);                               /* the app adds one of the new size again */
    gpu_pull_all(w);
    gpu_drop(w);
    uint32_t *stand = win_px_alloc(bytes);      /* no memory: the new buffer is shown at once */
    uint32_t bg = PAL(BG) & 0xFFFFFF;
    const struct gfx_surface *shown = w->stand ? &w->stand_surf : &w->surf;
    int from = shown->scale ? shown->scale : 100;
    int sw = shown->w * bs / from, sh = shown->h * bs / from;          /* what was shown, at the new scale */
    int keep_w = sw < bw ? sw : bw, keep_h = sh < bh ? sh : bh;
    for (int y = 0; y < bh; y++) {
        uint32_t *row = &px[(size_t)y * bw];
        int n = y < keep_h ? keep_w : 0;
        if (n && from == bs) memcpy(row, &shown->px[(size_t)y * shown->stride], (size_t)n * 4);
        for (int x = n; x < bw; x++) row[x] = bg;
    }
    if (from != bs)
        winlayers_blend(px, bw, (const int[4]){ 0, 0, keep_w, keep_h }, shown->px, shown->w, shown->h, 0, 0, sw, sh, 255, 0);
    if (stand) memcpy(stand, px, bytes);
    stand_drop(w);
    if (w->old_px) px_release(w, w->old_px, w->old_bytes);      /* resized twice before the app fetched the surface */
    w->old_px = w->px;                          /* the app may still be drawing into it for a moment */
    w->old_bytes = (size_t)w->surf.w * w->surf.h * 4;
    w->px = px;
    w->w = cw; w->h = ch;
    surf_set(&w->surf, px, bw, bh, bs);
    if (stand) {
        w->stand = stand;
        surf_set(&w->stand_surf, stand, bw, bh, bs);
        w->stand_until = millis() + STAND_MS;
    }
    w->pdirty = false;
    w->restore_due = false;
    if (fr_pending(&w->fr)) frame_answer(w, WIN_FRAME_NOT_SHOWN, 0);      /* it was for the old size */
    push_event(w, &(struct win_event){ .type = WIN_EV_RESIZE, .x = cw, .y = ch });
    scene_dirty = true;
    return true;
}

static bool fit_maximized(struct win *w)
{
    struct display_rect a = work_area(true);
    w->x = a.x0; w->y = a.y0;
    return resize_client(w, a.x1 - a.x0, a.y1 - a.y0 - top_h(w));
}

static void toggle_maximize(struct win *w)
{
    if (!w->resizable) return;                  /* only apps that handle WIN_EV_RESIZE can be maximized */
    enum anim_kind kind = w->maxed ? ANIM_UNMAXIMIZE : ANIM_MAXIMIZE;
    struct anim_pose before = frame_pose(w);
    struct winanim_pic pic = may_transition(w) ? picture_of(w) : (struct winanim_pic){ 0 };
    if (!w->maxed) {
        w->rx = w->x; w->ry = w->y; w->rw = w->w; w->rh = w->h;
        w->maxed = true;
        if (!fit_maximized(w)) {                /* no memory for the larger one: it stays as it was */
            w->maxed = false;
            w->x = w->rx; w->y = w->ry;
        }
    } else {
        w->maxed = false;
        w->x = w->rx; w->y = w->ry;
        resize_client(w, w->rw, w->rh);
    }
    transition_resize(w, kind, before, pic);
}

/* Is there a chip that leads to the window? Not for an app whose oldest window is the desktop and whose other
 * windows ask for no chip: minimising one of those would lose it. */
static bool app_has_chip(const struct win *w)
{
    for_each_win(o) if (o->owner == w->owner && o->owner_serial == w->owner_serial && has_chip(o)) return true;
    return false;
}

static void minimize_over(struct win *w, void *had_focus)
{
    if (stays_above(w)) return;                                 /* a question of the system stays where it is */
    transition_minimize(w);
    w->minimized = true;
    w->no_idle_lock = false;
    if (focus_id == w->id) *(bool *)had_focus = true;
}

static void minimize_window(struct win *w)
{
    w = base_of(w);                                             /* a question goes away with its window */
    if (w->trusted) return;                                     /* it has no chip to come back by: answer or close */
    for_each_win(o)
        if (o->trusted && o->over && base_of(o) == w) return;   /* a question of the system is answered first */
    if (!app_has_chip(w)) return;                               /* nothing could bring it back */
    if (w->full) fullscreen_leave();
    transition_minimize(w);
    w->minimized = true;
    w->no_idle_lock = false;
    bool had_focus = focus_id == w->id;
    each_over(w->id, minimize_over, &had_focus);
    if (had_focus) focus_topmost();
    scene_dirty = true;
}

/* The system call has checked that `base` was named by the program that started the owner of `id`, and that
 * both are system programs. Ids are never used twice, so a `base` that is still there is still that window. */
/* A question stands over the middle of what asks it, and stays whole on the screen. */
static void stand_over(struct win *w, const struct win *b)
{
    if (b->full) fullscreen_leave();            /* a question or a guest is not put over a full screen */
    w->over = b->id;
    w->x = b->x + (b->w - w->w) / 2;
    int under = is_bottom(b) ? PANEL_H : 0;     /* over the desktop: the middle of what shows below the bar */
    w->y = b->y + under + (b->h + top_h(b) - under - w->h - top_h(w)) / 2;
    clamp_pos(w);
    if (stays_above(w)) {                               /* a question over a prompt rises into its band */
        order_remove(w->id);
        order[norder++] = w->id;
        order_sink();
        /* and takes the keyboard from the prompt: win_create() could not, not knowing yet whose question it was */
        if (focus_id == b->id) set_focus(w->id);
    }
    scene_dirty = true;
}

/* Does any window stand over `id`? One that has a question cannot become a question itself: so there are no
 * circles, and no stack higher than the one win_set_over allows. */
static bool has_over(int id)
{
    for_each_win(w) if (w->over == id) return true;
    return false;
}

#ifdef C3OS_TEST
uint32_t win_test_guest_delay_ms;   /* gui/test_hooks.c, "guestgap": hold a new guest window before it is marked */
#endif

int win_set_over_guest(int id, int base)
{
    int r = -1;
#ifdef C3OS_TEST
    if (win_test_guest_delay_ms) task_sleep(win_test_guest_delay_ms);
#endif
    rmutex_lock(&lock);
    struct win *w = by_id(id), *b = by_id(base);
    if (w && b && w != b && !w->over && !has_over(w->id) && !b->over && !w->trusted && !b->trusted &&
        !is_bottom(w) && !is_bottom(b) && !w->full && !(w->flags & WIN_F_TITLE_TABS)) {
        w->guest = true;
        stand_over(w, b);
        r = 0;
    }
    unlock_and_wake();
    return r;
}

int win_set_over(int id, int base)
{
    int r = -1;
    rmutex_lock(&lock);
    struct win *w = by_id(id), *b = by_id(base);
    /* One level only: a question of a question, or of itself, would leave a window without a bar icon. A guest
     * (win_set_over_guest) is the exception: it may have a question of its own, and nothing stands on that one.
     * A guest stays where it was put: moved over a window of its own program, it would shut that one's input. */
    if (w && b && w != b && !w->guest && !has_over(w->id) && (!b->over || b->guest) &&
        !is_bottom(w) && !w->full && !(w->flags & WIN_F_TITLE_TABS)) {
        stand_over(w, b);
        r = 0;
    }
    unlock_and_wake();
    return r;
}

#define FILEPICK_ATTACH_MS 5000     /* a dialog that comes later than this is not expected any more */

/* Since the request: did the user press something, or did a window other than `w` get the focus after `b` had it? */
static bool moved_on(const struct win *w, const struct win *b, uint32_t since)
{
    if (millis() - since > FILEPICK_ATTACH_MS || (int32_t)(real_press_ms - since) > 0) return true;
    for_each_win(o)
        if (o != w && o->focused_at > b->focused_at) return true;
    return false;
}

/* The chooser's window becomes a question of the system that stands over `base`, the window of another program: it
 * takes no injected input, nothing covers it, and it moves and goes with `base`. */
int win_filepick_attach(int id, int base, uint32_t since)
{
    int r = -C3_EPERM;
    rmutex_lock(&lock);
    struct win *w = by_id(id), *b = by_id(base);
    if (w && b && w != b && !w->over && !has_over(w->id) && !b->over && !w->trusted && !is_bottom(b) &&
        session_state() == SESSION_ACTIVE && !session_shield() && !system_prompt() && !moved_on(w, b, since) &&
        !win_set_trusted(id)) {
        w->guest = true;
        b->minimized = false;
        stand_over(w, b);
        raise(b->id);
        r = 0;
    }
    unlock_and_wake();
    return r;
}

/* An app brings one of its own windows forward (include/win.h). Only the app that has the focus may: raising
 * moves the keyboard, and must not take it from what the user is working in. Nothing is moved while a trusted
 * window is on screen (a prompt keeps the keyboard and stays on top) or while the session is not active. */
int win_raise(int id)
{
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    int r = -1;
    if (w) {
        const struct win *f = by_id(focus_id);
        bool own = w->owner == me->id && w->owner_serial == me->serial;
        bool focused = f && f->owner == me->id && f->owner_serial == me->serial;
        r = WIN_ERR_PERM;
        if (own && focused && may_raise(w)) { raise(id); r = 0; }
    }
    unlock_and_wake();
    return r;
}

/* A resizable window that has shown nothing yet opens no larger than the free area, so that the dock does not
 * cover it, and never below its minimum size. Called again when the app names its minimum. */
static void fit_opened(struct win *w)
{
    if (!w->resizable || w->presents || w->maxed || w->full) return;
    struct display_rect a = work_area(false);
    int th = top_h(w), cw = a.x1 - a.x0 - 8, ch = a.y1 - a.y0 - th - 8;      /* the margin of a new window */
    if (cw < w->min_w) cw = w->min_w;
    if (ch < w->min_h) ch = w->min_h;
    if (cw > w->open_w) cw = w->open_w;
    if (ch > w->open_h) ch = w->open_h;
    if (cw == w->w && ch == w->h) return;
    transition_stop(w->id);                                     /* a new size is shown at once */
    if (!resize_client(w, cw, ch)) return;
    if (w->x + cw > a.x1 - 4) w->x = a.x1 - 4 - cw;
    if (w->y + ch + th > a.y1 - 4) w->y = a.y1 - 4 - ch - th;
    if (w->x < a.x0 + 4) w->x = a.x0 + 4;
    if (w->y < a.y0 + 4) w->y = a.y0 + 4;
}

void win_set_resizable(int id)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w && !is_bottom(w)) { w->resizable = true; fit_opened(w); scene_dirty = true; }
    unlock_and_wake();
}

/* The app asks for the drag that a press on the title bar starts. Only while the left button is held after
 * it went down in this window (grab_left), so an app cannot make a window follow the pointer at other times. */
int win_begin_move(int id)
{
    int r = -1;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w && !is_bottom(w) && grab_id == id && grab_left && drag_id < 0 && !w->maxed && !w->full) {
        drag_id = id; drag_dx = mx - w->x; drag_dy = my - w->y;
        drag_x0 = w->x; drag_y0 = w->y;
        drag_moves = true;                      /* the app has seen that it is a drag */
        r = 0;
    }
    unlock_and_wake();
    return r;
}

void win_work_area(struct win_rect *out)
{
    rmutex_lock(&lock);
    struct display_rect a = work_area(false);
    int sw, sh;
    win_screen_size(&sw, &sh);
    if (a.x1 <= a.x0) a = (struct display_rect){ 0, PANEL_H, sw, sh };   /* before the display is set up */
    *out = (struct win_rect){ a.x0, a.y0, a.x1 - a.x0, a.y1 - a.y0 };
    rmutex_unlock(&lock);
}

int win_get_rect(int id, struct win_rect *out)
{
    int r = -1;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w && out) { *out = (struct win_rect){ w->x, w->y, w->w, w->h }; r = 0; }
    rmutex_unlock(&lock);
    return r;
}

bool win_minimized(int id)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    bool r = w && w->minimized;
    rmutex_unlock(&lock);
    return r;
}

void win_set_min_size(int id, int w, int h)
{
    rmutex_lock(&lock);
    struct win *win = by_id(id);
    if (win) {
        win->min_w = w < WIN_MIN_W ? WIN_MIN_W : w > GUI_W ? GUI_W : w;
        win->min_h = h < WIN_MIN_H ? WIN_MIN_H : h > GUI_H - PANEL_H - top_h(win) ? GUI_H - PANEL_H - top_h(win) : h;
        fit_opened(win);
    }
    unlock_and_wake();
}

int win_resize(int id, int w, int h)
{
    int r = -1;
    rmutex_lock(&lock);
    struct win *win = by_id(id);
    if (win && !is_bottom(win) && !win->full) {
        int max_h = GUI_H - PANEL_H - top_h(win);
        if (w > GUI_W) w = GUI_W;
        if (h > max_h) h = max_h;
        if (w < WIN_MIN_W) w = WIN_MIN_W;
        if (h < min_client_h(win)) h = min_client_h(win);
        win->open_w = w; win->open_h = h;                               /* the app chose a size: keep to it */
        if (w != win->w || h != win->h) transition_stop(win->id);       /* a new size is shown at once */
        if ((w == win->w && h == win->h) || resize_client(win, w, h)) {
            /* an explicit size ends the maximized state, at the place the window had before it */
            if (win->maxed) { win->maxed = false; win->x = win->rx; win->y = win->ry; }
            clamp_pos(win);
            scene_dirty = true;
            r = 0;
        }
    }
    unlock_and_wake();
    return r;
}

static bool shown_1to1(const struct win *w);
static bool square_frames;              /* draw_window() draws a picture: the corners come from the scene */

/* A client picture of another size than its place (a window that does not follow the interface size, or has not
 * drawn at it yet): stretched, with the bottom corners rounded by r, or all four */
static void blend_client(struct gfx_surface *s, int x, int y, int cw, int ch, const struct gfx_surface *src, int r,
                         bool round_top)
{
    int cut = ch > r ? ch - r : 0, top = round_top && r < cut ? r : 0;
    const struct { int y0, y1, radius; } part[] = { { 0, top, r }, { top, cut, 0 }, { cut, ch, r } };
    for (int i = 0; i < 3; i++) {
        int clip[4] = { x, y + part[i].y0, x + cw, y + part[i].y1 };
        if (clip[0] < s->cx0) clip[0] = s->cx0;
        if (clip[1] < s->cy0) clip[1] = s->cy0;
        if (clip[2] > s->cx1) clip[2] = s->cx1;
        if (clip[3] > s->cy1) clip[3] = s->cy1;
        if (clip[0] >= clip[2] || clip[1] >= clip[3]) continue;
        winlayers_blend(s->px, s->stride, clip, src->px, src->stride, src->h, x, y, cw, ch, 255, part[i].radius);
    }
}

/* The frame, its bar and the client picture of w into s, at the window's place.
 *
 * At 100 % everything is drawn straight into s. At another size the frame is drawn into a view of s that begins
 * at the window's real corner, so that frame and client round alike: 'ox, oy' are that corner in the view's real
 * pixels (0 then), 'lx, ly' in its logical ones. */
static void draw_window(struct gfx_surface *s, struct win *w, bool focused)
{
    int ow = w->w;
    int r = square_frames ? 0 : win_radius(w);
    const struct wgeo g = geo(w);
    const struct gfx_surface *client = w->stand ? &w->stand_surf : &w->surf;
    if (client == &w->surf && !(square_frames && w->gpu.apart)) {       /* what the clip lets through */
        int cx = g.x, cy = g.y + g.top;
        if (shown_1to1(w)) gpu_pull(w, (struct display_rect){ s->cx0 - cx, s->cy0 - cy, s->cx1 - cx, s->cy1 - cy });
        else gpu_pull_all(w);
    }
    struct gfx_surface view;
    struct gfx_surface *t = s;
    int lx = w->x, ly = w->y, ox = w->x, oy = w->y, px = mx, py = my, wx = w->x, wy = w->y;
    if (ui_pct != 100) {
        view = *s;
        view.px = s->px + (ptrdiff_t)g.y * s->stride + g.x;
        view.cx0 -= g.x; view.cx1 -= g.x; view.cy0 -= g.y; view.cy1 -= g.y;
        view.w -= g.x; view.h -= g.y;
        t = &view;
        mx -= w->x; my -= w->y;                 /* the title bar buttons under the pointer */
        lx = ly = ox = oy = 0;
        w->x = w->y = 0;
    }
    const int saved = t->scale;
#define REAL_PIXELS()    (t->scale = 0)         /* for what is placed by the window's real geometry */
#define LOGICAL_PIXELS() (t->scale = saved)
    int rr = PX(r), line = ui_pct == 100 ? UI_DS_BORDER : gfx_line_px(UI_DS_BORDER, ui_pct);
    bool one_to_one = client->w == g.w && client->h == g.ch;
    if (!title_h(w)) {                                      /* frameless: only the client area and the border */
        REAL_PIXELS();
        if (one_to_one) blit_rounded(t, ox, oy, client, rr);
        else blend_client(t, ox, oy, g.w, g.ch, client, rr, true);
        if (!is_bottom(w) && !(w->flags & WIN_F_COVER) && !w->full)
            gfx_rrect_border(t, ox, oy, g.w, g.h, rr, line, focused && !is_popup(w) && !(w->flags & WIN_F_FLOATING) ? accent_line() : DS(LINE));
        LOGICAL_PIXELS();
    } else {
        /* No shadow: a flat frame with a 1 px border. The title bar is the surface color with a line under it. */
        REAL_PIXELS();
        gfx_rrect(t, ox, oy, g.w, g.h, rr, DS(SURFACE));
        gfx_fill_real(t, ox, oy + PX(TITLE_H) - line, g.w, line, DS(LINE));
        LOGICAL_PIXELS();
        /* window buttons, left: close, minimize, maximize */
        bool group_hot = tb_button(w, mx, my) >= 0;
        int cy = ly + TITLE_H / 2;
        for (int i = 0; i < 3; i++) {
            int cx = lx + UI_TB_X + UI_TB_DOT / 2 + i * UI_TB_STEP;
            uint32_t col = i == 0 ? UI_DS_TB_CLOSE : (i == 1 ? UI_DS_TB_MIN : UI_DS_TB_MAX);
            if (i == 2 && !w->resizable) col = DS(LINE);                /* maximize is not available for this app */
            gfx_rrect(t, cx - UI_TB_DOT / 2, cy - UI_TB_DOT / 2, UI_TB_DOT, UI_TB_DOT, UI_TB_DOT / 2, col);
            if (group_hot && focused) {
                uint32_t c = DS(ON_ACCENT);
                if (i == 0) { gfx_line(t, cx - 2, cy - 2, cx + 2, cy + 2, 1, c); gfx_line(t, cx + 2, cy - 2, cx - 2, cy + 2, 1, c); }
                else if (i == 1) gfx_fill(t, cx - 2, cy, 5, 1, c);
                else if (w->resizable) { gfx_fill(t, cx - 2, cy, 5, 1, c); gfx_fill(t, cx, cy - 2, 1, 5, c); }
            }
        }
        int fh = gfx_font_height(UI_FONT_BAR);
        int tw = gfx_text_width(UI_FONT_BAR, w->title);
        int maxw = ow - 2 * (UI_TB_X + 3 * UI_TB_STEP);
        if (!strip_w(w)) {                                  /* a strip of tabs takes the title's place */
            const int keep[4] = { t->cx0, t->cy0, t->cx1, t->cy1 };
            gfx_clip(t, lx + UI_TB_X + 3 * UI_TB_STEP, ly, maxw > 0 ? maxw : 0, TITLE_H);
            gfx_text(t, UI_FONT_BAR, lx + (ow - (tw < maxw ? tw : maxw)) / 2, ly + (TITLE_H - fh) / 2, w->title, focused ? DS(TEXT) : DS(DIM));
            t->cx0 = keep[0]; t->cy0 = keep[1]; t->cx1 = keep[2]; t->cy1 = keep[3];
        }
        REAL_PIXELS();
        if (tabbed(w) && one_to_one) {                      /* the strip, then the rows below the bar */
            int th = PX(TITLE_H);
            if (strip_w(w)) gfx_blit(t, ox + PX(TABS_X), oy, client, PX(TABS_X), 0, PX(TABS_X + strip_w(w)) - PX(TABS_X), th);
            struct gfx_surface below;
            gfx_surface_init(&below, client->px + (size_t)th * client->stride, client->w, client->h - th, client->stride);
            blit_rounded_bottom(t, ox, oy + th, &below, rr);
        } else if (tabbed(w)) {
            const int keep[4] = { t->cx0, t->cy0, t->cx1, t->cy1 };
            gfx_fill_hole(NULL, 0, 0, 0, 0);
            if (strip_w(w)) {
                gfx_clip(t, ox + PX(TABS_X), oy, PX(TABS_X + strip_w(w)) - PX(TABS_X), PX(TITLE_H));
                blend_client(t, ox, oy, g.w, g.ch, client, 0, false);
                t->cx0 = keep[0]; t->cy0 = keep[1]; t->cx1 = keep[2]; t->cy1 = keep[3];
            }
            gfx_clip(t, ox, oy + PX(TITLE_H), g.w, g.h - PX(TITLE_H));
            blend_client(t, ox, oy, g.w, g.ch, client, rr, false);
            t->cx0 = keep[0]; t->cy0 = keep[1]; t->cx1 = keep[2]; t->cy1 = keep[3];
        } else if (one_to_one) blit_rounded_bottom(t, ox, oy + g.top, client, rr);
        else {
            gfx_fill_hole(NULL, 0, 0, 0, 0);
            blend_client(t, ox, oy + g.top, g.w, g.ch, client, rr, false);
        }
        gfx_rrect_border(t, ox, oy, g.w, g.h, rr, line, focused ? accent_line() : DS(LINE));
        LOGICAL_PIXELS();
    }
#undef REAL_PIXELS
#undef LOGICAL_PIXELS
    if (ui_pct != 100) {
        w->x = wx; w->y = wy;
        mx = px; my = py;
    }
}

/* ---- damage: only what changed is redrawn ----
 * Code that changes what is on screen calls damage() with the rectangle (or sets scene_dirty for "everything",
 * which stays correct for any code that does not know better). Each frame redraws the damaged rectangles of
 * the scene back to front, clipped, and hands just those to the display. */
static bool scene_shown;        /* the scene holds a composed picture (false until the first frame) */
#define MAX_DMG    16
#define SHADOW_PAD 0            /* a window paints nothing beyond its frame: there are no shadows */
static struct display_rect dmg[MAX_DMG];
static int ndmg;
static uint32_t ndamage;         /* counts the calls of damage() that added something */

static int rect_area(struct display_rect r) { return (r.x1 - r.x0) * (r.y1 - r.y0); }
static bool rect_inside(struct display_rect a, struct display_rect b) { return a.x0 >= b.x0 && a.y0 >= b.y0 && a.x1 <= b.x1 && a.y1 <= b.y1; }
static bool rect_clip(struct display_rect *r, struct display_rect c)        /* r = r intersected with c; false if nothing is left */
{
    if (r->x0 < c.x0) r->x0 = c.x0;
    if (r->y0 < c.y0) r->y0 = c.y0;
    if (r->x1 > c.x1) r->x1 = c.x1;
    if (r->y1 > c.y1) r->y1 = c.y1;
    return r->x1 > r->x0 && r->y1 > r->y0;
}
static struct display_rect rect_union(struct display_rect a, struct display_rect b)
{
    return (struct display_rect){ a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0, a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1 };
}

/* dmg[] is in real pixels. Call with the lock held. */
static void damage_real(struct display_rect r)
{
    if (!rect_clip(&r, (struct display_rect){ 0, 0, screen_w, screen_h })) return;
    ndamage++;
    for (bool again = true; again; ) {                      /* join rectangles when that does not add pixels */
        again = false;
        for (int i = 0; i < ndmg; i++) {
            struct display_rect u = rect_union(r, dmg[i]);
            if (rect_area(u) <= rect_area(r) + rect_area(dmg[i])) { r = u; dmg[i] = dmg[--ndmg]; again = true; break; }
        }
    }
    if (ndmg == MAX_DMG) {
        for (int i = 0; i < ndmg; i++) r = rect_union(r, dmg[i]);
        ndmg = 0;
    }
    dmg[ndmg++] = r;
}

/* The same for a logical rectangle */
static void damage(int x, int y, int w, int h) { damage_real(real_of(x, y, w, h)); }

/* The frame with its shadow, in real pixels as win_core() */
static struct display_rect win_bounds(const struct win *w)
{
    const struct wgeo g = geo(w);
    struct display_rect r = { g.x - SHADOW_PAD, g.y - SHADOW_PAD, g.x + g.w + SHADOW_PAD, g.y + g.h + SHADOW_PAD };
    if (ui_pct != 100 && w->x + w->w >= log_w) r.x1 = screen_w;     /* scene_smear() fills what lies beyond */
    if (ui_pct != 100 && w->y + top_h(w) + w->h >= log_h) r.y1 = screen_h;
    return r;
}
/* The part a window covers with opaque pixels: everything but the rows with rounded corners */
static struct display_rect win_core(const struct win *w)
{
    if (winanim_running(w->id)) return (struct display_rect){ 0, 0, 0, 0 };     /* moves or fades: nowhere */
    int r = PX(win_radius(w));
    const struct wgeo g = geo(w);
    return (struct display_rect){ g.x, g.y + r, g.x + g.w, g.y + g.h - r };
}
static void damage_win(const struct win *w)
{
    damage_real(win_bounds(w));
}

/* ---- full screen (include/win.h, win_set_fullscreen; docs/graphics/gui.md, "Full screen") ----
 * A full screen window keeps its place in the stack and the focus; its client area is the screen, and the top
 * bar and the notifications are not drawn. It is over as soon as anything else must be seen: focus loss, the
 * Super key, a prompt of the system, the lock, the shutdown panel. The rules of entering are in
 * gui/fullscreen.c. All with the lock held. */
static struct display_rect hint_rect(void)
{
    int x, y, w, h;
    fs_hint_rect(GUI_W, &x, &y, &w, &h);
    return (struct display_rect){ x, y, x + w, y + h };
}

static void hint_end(void)
{
    if (!hint_on) return;
    hint_on = false;
    struct display_rect r = hint_rect();
    damage(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
}

/* A notification card or toast at (x, y)? Behind a WIN_F_COVER window none is shown; over a full screen window only
 * alarms are (notify_set_full), and the module answers for those. */
static bool note_at(int x, int y) { return !screen_covered() && notify_covers(x, y); }
/* Is row y the top bar's? Not while a window covers the screen, in full screen or as WIN_F_COVER */
static bool on_bar(int y) { return full_id < 0 && !screen_covered() && y < PANEL_H; }

/* The privacy signs stand alone at the top right of a full screen window */
static int full_signs(struct privsign out[PRIV_KINDS]) { return full_id < 0 ? 0 : privsign_layout_fixed(GUI_W, out); }

static struct display_rect signs_rect(void)
{
    struct privsign s[PRIV_KINDS];
    int n = full_signs(s);
    return n ? (struct display_rect){ s[n - 1].x, 0, GUI_W, PANEL_H } : (struct display_rect){ 0, 0, 0, 0 };
}

/* Where they are when all are on: what to draw again when one comes or goes */
#define SIGNS_ROOM_W  (PRIV_KINDS * CELL + (PRIV_KINDS - 1) * UI_BLOCK_GAP)

/* The x of the sign at (x, y), or -1 */
static int sign_at(int x, int y)
{
    struct privsign s[PRIV_KINDS];
    int n = full_signs(s);
    for (int i = 0; i < n && y < PANEL_H; i++)
        if (x >= s[i].x && x < s[i].x + s[i].w) return s[i].x;
    return -1;
}

/* A key press, a click or a move of the user's own */
static void real_input(void)
{
    uint32_t now = millis();
    if (full_id >= 0 && fs_hint_again(full_foreign, now - real_input_ms)) {
        struct display_rect r = hint_rect();
        hint_on = true;
        hint_until = now + FS_HINT_MS;
        damage(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
    }
    real_input_ms = now;
}

/* No window is full screen any more: what belongs to that state goes, also when the window is just gone */
static void fullscreen_clear(void)
{
    full_id = -1;
    hint_on = pointer_hidden = false;
    notify_set_full(false);
}

static void fullscreen_leave(void)
{
    struct win *w = by_id(full_id);
    fullscreen_clear();
    if (!w) return;
    w->full = false;
    bool sized;
    if (w->full_maxed) {
        w->maxed = true;
        sized = fit_maximized(w);
    } else {
        w->x = w->full_x; w->y = w->full_y;
        sized = resize_client(w, w->full_w, w->full_h);
        keep_reachable(w);
    }
    w->restore_due = !sized;            /* no memory for the old size: fullscreen_tick() tries again */
    restore_tried_ms = millis();
    scene_dirty = true;
}

static int fullscreen_enter(struct win *w)
{
    transition_end_all();
    w->full_maxed = w->maxed;
    w->full_x = w->x; w->full_y = w->y; w->full_w = w->w; w->full_h = w->h;
    w->full = true;
    w->maxed = false;
    if (!resize_client(w, GUI_W, GUI_H)) {
        w->full = false;
        w->maxed = w->full_maxed;
        return -C3_ENOMEM;
    }
    w->x = w->y = 0;
    if (drag_id == w->id) drag_id = -1;
    if (rs.id == w->id) rs.id = -1;
    pop.kind = P_NONE;
    full_id = w->id;
    raise(w->id);
    hint_on = true;
    real_input_ms = millis();
    hint_until = real_input_ms + FS_HINT_MS;
    notify_set_full(true);
    scene_dirty = true;
    return 0;
}

/* Something of the system is on the screen or about to be drawn */
static bool system_prompt(void)
{
    return gui_trusted_prompt_showing() || trusted_shown() || ending_overlaps(0, 0, GUI_W, GUI_H);
}

/* Does another window have the keyboard, or stand on the full screen one? */
static bool full_covered(void)
{
    if (focus_id != full_id) return true;
    int at = 0;
    while (at < norder && order[at] != full_id) at++;
    for (int i = at + 1; i < norder; i++) {
        const struct win *w = by_id(order[i]);
        if (w && !w->minimized) return true;
    }
    for_each_win(w) if (!w->minimized && w->over == full_id) return true;
    return false;
}

/* Once a turn of the display server, before a frame is drawn */
static void fullscreen_tick(void)
{
    if (pasted.win >= 0 && system_prompt()) paste_end();    /* for one that opens without a call: the shutdown panel */
    if (full_id >= 0 && (session_shield() || system_prompt() || full_covered())) fullscreen_leave();
    if (lock_id >= 0 && (session_shield() || system_prompt())) pointer_lock_end();
    /* once a second: an allocation that fails costs, the file cache among other things */
    bool retry = millis() - restore_tried_ms >= 1000;
    if (retry) restore_tried_ms = millis();
    for (struct win *w = wins_first; retry && w; w = w->next) {
        if (!w->used || !w->restore_due || w->full) continue;
        if (w->maxed) w->restore_due = !fit_maximized(w);
        else if (resize_client(w, w->full_w, w->full_h)) keep_reachable(w);
    }
    if (hint_on && (int32_t)(millis() - hint_until) >= 0) hint_end();
}

int win_set_fullscreen(int id, int on)
{
    /* before the lock: whose window this is. A process has its own only (proc/sys_c3.c); is_system is the
     * origin "system image", a signed update of one included */
    const struct proc *me = proc_current();
    bool foreign = me && !me->is_system;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    int r = -C3_ENOENT;
    if (w && (!on || w->full)) {
        if (!on && w->full) fullscreen_leave();
        r = 0;
    } else if (w) {
        const struct fs_asker a = {
            .locked = session_state() != SESSION_ACTIVE,
            .prompt = system_prompt(),
            .focused = focus_id == id,
            .dialog = w->over || has_over(id),
            .frameless = (w->flags & WIN_F_FRAMELESS) != 0,
            .trusted = w->trusted,
        };
        r = fs_may_enter(&a, &w->press, millis());
        if (!r) r = fullscreen_enter(w);
        if (!r) {
            fs_used(&w->press);
            full_foreign = foreign;
        }
    }
    unlock_and_wake();
    return r;
}

bool win_is_fullscreen(int id)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    bool r = w && w->full;
    rmutex_unlock(&lock);
    return r;
}

/* ---- pointer lock (include/win.h, win_set_pointer_lock) ----
 * While lock_id is a window, the pointer stays and is hidden, and the device's moves go to that window as
 * WIN_EV_RAW_MOTION. Every way out of the window's hands ends it, as for full screen. All with the lock held. */
static int lock_ax, lock_ay;            /* a tablet's last position: its moves are the differences */

static void pointer_lock_end(void)
{
    if (lock_id < 0) return;
    struct win *w = by_id(lock_id);
    lock_id = -1;
    if (w) push_event(w, &(struct win_event){ .type = WIN_EV_POINTER_LOCK, .down = 0 });
}

int win_set_pointer_lock(int id, int on)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    int r = w ? 0 : -C3_ENOENT;
    if (w && !on && lock_id == id) lock_id = -1;
    else if (w && on && lock_id != id) {
        const struct fs_asker a = {
            .locked = session_state() != SESSION_ACTIVE,
            .prompt = system_prompt(),
            .focused = focus_id == id,
            .dialog = w->over || has_over(id),
            .trusted = w->trusted,
        };
        r = fs_may_enter(&a, &w->press, millis());
        if (!r) {
            lock_ax = rmx; lock_ay = rmy;           /* a tablet's moves count from the pointer */
            /* A lock asked with a key may find the pointer elsewhere: into the window, where its clicks go */
            if ((win_at(mx, my) != w || !in_client(w, mx, my))
                && pointer_set(PX(w->x + w->w / 2), PX(w->y + top_h(w) + w->h / 2))) pointer_move();
            lock_id = id;
        }
    }
    unlock_and_wake();
    return r;
}

/* The device's move, as it came: to the locked window */
static void raw_motion(int dx, int dy)
{
    struct win *w = by_id(lock_id);
    if (w && (dx || dy)) push_event(w, &(struct win_event){ .type = WIN_EV_RAW_MOTION, .mods = (uint8_t)mods, .x = dx, .y = dy });
}

int win_hide_pointer(int id)
{
    rmutex_lock(&lock);
    int r = id == full_id && by_id(id) ? 0 : -1;
    if (!r) pointer_hidden = true;
    unlock_and_wake();
    return r;
}

/* ---- window transitions (docs/ui/animations.md, gui/winanim.h) ----
 * The hooks keep the table of running transitions and damage what it says. A moving window is left out of the
 * scene and the composer draws it at its pose (transition_layers below); without a composer, or with more
 * windows than it has layers for, the CPU blends it into the scene. Menus, popups and notifications are never passed here. All with the lock
 * held. */
static bool composited;                 /* this frame goes to a composer that draws the screen */
static bool apart;                      /* and that composer draws the moving windows as layers of their own */
/* What the layers need and a closed window can no longer tell: its place in the stack and its corners.
 * live: the picture follows the window (it is not the picture of a frame that is gone). */
static struct { int id, at, radius; bool live; } moving[ANIM_MAX];

static bool drawn_as_layer(const struct win *w) { return apart && winanim_running(w->id); }

/* ---- a layer per window (docs/graphics/gpu-compositor.md) ----
 * While 'layered', the scene is composed only where show() cuts it out (cpu_areas()); windows are drawn as
 * pictures into the composer's window room. */
static bool layered;
static bool shot_wanted;                /* a screenshot waits for a whole scene: compose it once without layers */
/* The full screen window's own buffer is the screen (direct_window()): the scene is not whole, as with layers */
static bool direct;
static struct composer_room room;
/* The window room grows and shrinks by half a screen, up to COMPOSE_WINDOW_SCREENS screens */
#define ROOM_CHUNKS  (2 * COMPOSE_WINDOW_SCREENS)
#define ROOM_CHUNK   (GUI_H / 2)                /* rows */
#define SHRINK_US    5000000u                   /* this long less is enough before the room shrinks */
static uint64_t shrink_since;                   /* since when, 0: the room is not larger than needed */
static bool blend_moving;                       /* composing a CPU area: moving windows are drawn too */

static void picture_sync(struct win *w, struct winlayer *p, int x0, int y0, int x1, int y1);
static void moving_pictures(void);
static void closed_blend(int at, struct display_rect r);
static void running_blend(int id, struct display_rect r);

/* The composer draws every window above a moving one as a layer of its own (transition_layers). With more shown
 * than it has layers for, the CPU draws the transitions instead */
static bool few_windows(void)
{
    int n = 0;
    for_each_win(w) n += !w->minimized;
    return n <= WINLAYERS_MAX;
}

/* Nothing moves while the session is locked or something the user must decide on is on screen, and a window
 * of that kind never moves itself */
static bool may_transition(const struct win *w)
{
    return winanim_on() && !is_popup(w) && !is_bottom(w) && !is_overlay(w) &&
           full_id < 0 && !winswitch_panel() && !w->trusted && !(w->flags & WIN_F_COVER) && !session_shield() && !gui_trusted_prompt_showing() && !trusted_shown() &&
           !ending_overlaps(0, 0, GUI_W, GUI_H);
}

static struct anim_pose frame_pose(const struct win *w)
{
    const struct wgeo g = geo(w);
    return (struct anim_pose){ g.x, g.y, g.w, g.h, 255 };
}

/* The cell of the dock the window goes to: its app's. A question goes with its window. */
static bool chip_pose(struct win *w, struct anim_pose *out)
{
    dock_now(&dquery);
    int k = dock_cell_of(&dquery, app_of(base_of(w)));
    if (k < 0) return false;                                /* no cell at all: it fades where it is */
    const struct dock_rect *r = &dquery.plan.cell[k].r;
    *out = (struct anim_pose){ PX(r->x), PX(r->y), PX(r->w), PX(r->h), 255 };
    return true;
}

/* The window with its frame at the top left corner of s, which has the frame's size */
static void draw_alone(struct gfx_surface *s, struct win *w, bool focused)
{
    const struct wgeo g = geo(w);                           /* from the corner: the size at any place */
    gfx_fill_real(s, 0, 0, g.w, g.h, DS(DESKTOP));          /* behind the rounded corners */
    int x = w->x, y = w->y;
    w->x = w->y = 0;                                        /* draw_window draws at the window's place */
    draw_window(s, w, focused);
    w->x = x; w->y = y;
}

static void draw_picture(struct win *w, const struct winanim_pic *p)
{
    struct gfx_surface s;
    surf_set(&s, p->px, p->w, p->h, ui_pct);
    draw_alone(&s, w, w->id == focus_id);
}

/* The window's frame as it is now, drawn into pixels of its own. No memory: px is NULL. */
static struct winanim_pic picture_of(struct win *w)
{
    const struct wgeo g = geo(w);
    struct winanim_pic p = { .w = g.w, .h = g.h };
    p.px = winanim_pic_alloc(p.w, p.h);
    if (p.px) draw_picture(w, &p);
    return p;
}

/* End a transition now: what it drew last and the window itself are drawn again */
static void transition_stop(int id)
{
    struct display_rect last;
    if (!winanim_cancel(id, &last)) return;
    damage_real(last);
    const struct win *w = by_id(id);
    if (w && !w->minimized) damage_win(w);
}

/* Start a transition, or show the change at once where none may run or the table is full */
static void transition(struct win *w, enum anim_kind kind, struct anim_pose frame, const struct anim_pose *other,
                       struct winanim_pic pic)
{
    if (!winanim_start(w->id, kind, frame, other, pic, platform_time_us())) { transition_stop(w->id); return; }
    int slot = -1;                          /* its own entry, else one of a finished transition */
    for (int i = 0; i < ANIM_MAX; i++)
        if (moving[i].id == w->id) slot = i;
    for (int i = 0; i < ANIM_MAX && slot < 0; i++)
        if (!winanim_running(moving[i].id)) slot = i;
    if (slot < 0) return;
    int at = 0;
    while (at < norder && order[at] != w->id) at++;
    moving[slot].id = w->id;
    moving[slot].at = at;
    moving[slot].live = kind == ANIM_OPEN || kind == ANIM_MINIMIZE || kind == ANIM_RESTORE;
    moving[slot].radius = PX(win_radius(w));
}

/* What an opening window grows out of: the place that was just pressed, or for the first window of an app that
 * was started by keys, its cell in the dock. False: from its own middle. */
static bool open_origin(struct win *w, struct anim_pose *out)
{
    if (click.ms && millis() - click.ms < CLICK_OPENS_MS) {
        const struct wgeo g = geo(w);
        *out = (struct anim_pose){ click.x - g.w / 20, click.y - g.h / 20, g.w / 10, g.h / 10, 0 };
        click.ms = 0;                               /* one press, one window */
        return true;
    }
    struct win *oldest;
    return app_windows(app_of(w), &oldest) == 1 && chip_pose(w, out);
}

static void transition_open(struct win *w)
{
    struct winanim_pic pic = may_transition(w) ? picture_of(w) : (struct winanim_pic){ 0 };
    if (!pic.px) return;
    struct anim_pose from;
    bool has = open_origin(w, &from);
    transition(w, ANIM_OPEN, frame_pose(w), has ? &from : NULL, pic);
}

/* The window's pixels are about to go: it leaves as a picture, or at once */
static void transition_close(struct win *w)
{
    struct winanim_pic pic = !w->minimized && may_transition(w) ? picture_of(w) : (struct winanim_pic){ 0 };
    if (pic.px) transition(w, ANIM_CLOSE, frame_pose(w), NULL, pic);
    else transition_stop(w->id);
}

static void transition_to_bar(struct win *w, enum anim_kind kind)
{
    struct anim_pose chip;
    struct winanim_pic pic = may_transition(w) ? picture_of(w) : (struct winanim_pic){ 0 };
    if (!pic.px) { transition_stop(w->id); return; }
    bool has = chip_pose(w, &chip);
    transition(w, kind, frame_pose(w), has ? &chip : NULL, pic);
}
static void transition_minimize(struct win *w) { if (!w->minimized) transition_to_bar(w, ANIM_MINIMIZE); }
static void transition_restore(struct win *w) { transition_to_bar(w, ANIM_RESTORE); }

/* After a maximize or its undoing: from the picture of the old size to the new rectangle */
static void transition_resize(struct win *w, enum anim_kind kind, struct anim_pose before, struct winanim_pic pic)
{
    if (pic.px) transition(w, kind, frame_pose(w), &before, pic);
    else transition_stop(w->id);
}

/* One frame of what is running. A window that is dragged or resized by the pointer is where the pointer puts
 * it, so its transition ends. */
static void transition_frame(uint64_t now_us)
{
    if (drag_id >= 0) transition_stop(drag_id);
    if (rs.id >= 0) transition_stop(rs.id);
    if (!apart) moving_pictures();                  /* before the CPU draws them into the scene */
    struct winanim_now was[ANIM_MAX];
    int count = winanim_list(was);
    struct display_rect r[WINANIM_RECTS];
    int n = winanim_frame(now_us, r);
    for (int i = 0; i < n; i++) damage_real(r[i]);
    for (int i = 0; i < count; i++) {               /* one that has arrived gets what the picture lacks */
        const struct win *w = by_id(was[i].id);
        if (w && !w->minimized && !winanim_running(w->id)) damage_win(w);
    }
}

/* Before a frame is drawn: end the transitions where none may be drawn, whichever way that came about. The
 * order is fixed: transitions end, the composer's layers are gone with them, the CPU draws all of the screen,
 * and only then is it shown. */
static void transition_gate(void)
{
    composited = composer_ready && composer_ready();
    /* the panel of a shutdown lies over every window in the scene: nothing may move over it */
    bool secure = session_shield() || gui_trusted_prompt_showing() || trusted_shown() ||
                  ending_overlaps(0, 0, GUI_W, GUI_H);
    if (winanim_gate(composited, secure, screen_w, screen_h)) damage(0, 0, GUI_W, GUI_H);
    bool was = apart;
    apart = composited && few_windows();
    if (apart != was && winanim_active()) {         /* the moving windows change hands, mid-transition */
        if (!apart) moving_pictures();
        damage(0, 0, GUI_W, GUI_H);
    }
}

/* Something the user must decide on, or the lock, has just come up: nothing moves any more, and a frame the
 * composer still works on never reaches the screen. The next frame draws it. */
static void transition_end_all(void)
{
    winanim_cancel_all();
    if (composer_drop) composer_drop();
    scene_dirty = true;
}

/* Damage the parts of r that no window from order[above] up covers with its opaque part */
static void damage_visible(struct display_rect r, int above, int depth)
{
    /* each window in the way cuts the rectangle up: after a few cuts the rest is redrawn whole */
    for (int k = above; k < norder && depth < 6; k++) {
        struct win *f = by_id(order[k]);
        if (!f || f->minimized) continue;
        struct display_rect c = win_core(f);
        if (!rect_clip(&c, r)) continue;
        if (c.y0 > r.y0) damage_visible((struct display_rect){ r.x0, r.y0, r.x1, c.y0 }, k + 1, depth + 1);
        if (c.y1 < r.y1) damage_visible((struct display_rect){ r.x0, c.y1, r.x1, r.y1 }, k + 1, depth + 1);
        if (c.x0 > r.x0) damage_visible((struct display_rect){ r.x0, c.y0, c.x0, c.y1 }, k + 1, depth + 1);
        if (c.x1 < r.x1) damage_visible((struct display_rect){ c.x1, c.y0, r.x1, c.y1 }, k + 1, depth + 1);
        return;
    }
    damage_real(r);
}

/* A change inside window w: only where it can be seen */
static void damage_in_win_real(const struct win *w, struct display_rect r)
{
    if (w->minimized || !rect_clip(&r, (struct display_rect){ 0, 0, screen_w, screen_h })) return;
    int idx = norder;
    for (int i = 0; i < norder; i++) if (order[i] == w->id) idx = i;
    damage_visible(r, idx + 1, 0);
}

/* The same in the logical coordinates of the window's frame */
static void damage_in_win(const struct win *w, int x, int y, int ww, int hh)
{
    struct display_rect r = { w->x + x, w->y + y, w->x + x + ww, w->y + y + hh };
    if (ui_pct != 100) {
        r = (struct display_rect){ gfx_px_floor(x, ui_pct), gfx_px_floor(y, ui_pct), gfx_px_ceil(x + ww, ui_pct),
                                   gfx_px_ceil(y + hh, ui_pct) };
        const struct wgeo g = geo(w);
        if (!rect_clip(&r, (struct display_rect){ 0, 0, g.w, g.h })) return;
        r.x0 += g.x; r.x1 += g.x; r.y0 += g.y; r.y1 += g.y;
    }
    damage_in_win_real(w, r);
}

/* ---- presents that change nothing (or little) ----
 * Apps often present their whole window although only a text cursor blinked, or nothing at all. Where
 * nothing is drawn over a window, the scene holds an exact copy of its client pixels, so comparing the two
 * finds the rows that really changed. The comparison costs far less than composing the rows again. */
#define BAND_GAP  16             /* changed rows this close together are redrawn as one band */
#define MAX_BANDS 4
static bool px_same(const uint32_t *a, const uint32_t *b, int n)
{
    for (; n >= 8; n -= 8, a += 8, b += 8) {
        uint64_t p[4], q[4];
        __builtin_memcpy(p, a, 32);
        __builtin_memcpy(q, b, 32);
        if ((p[0] ^ q[0]) | (p[1] ^ q[1]) | (p[2] ^ q[2]) | (p[3] ^ q[3])) return false;
    }
    while (n-- > 0) if (*a++ != *b++) return false;
    return true;
}

/* Nothing is drawn over window order[idx]: no popup, no other window or shadow in front */
static bool win_unobscured(const struct win *w, int idx)
{
    if (pop.kind != P_NONE || clippop_up() || winanim_active() || ending_overlaps(w->x, w->y, w->w, top_h(w) + w->h)) return false;
    struct display_rect frame = win_bounds(w);
    struct display_rect under = real_rect(dk.area);
    if (rect_clip(&under, frame)) return false;
    for (int k = idx + 1; k < norder; k++) {
        struct win *f = by_id(order[k]);
        if (!f || f->minimized) continue;
        struct display_rect b = win_bounds(f);
        if (rect_clip(&b, frame)) return false;
    }
    return true;
}

/* The window's buffer lies on the screen pixel for pixel */
static bool shown_1to1(const struct win *w) { return w->surf.w == PX(w->w) && w->surf.h == PX(w->h); }

/* A change of the client area that is not compared: x0.. in logical pixels of it */
static void damage_client(const struct win *w, int x0, int y0, int x1, int y1)
{
    int m = shown_1to1(w) ? 0 : 1;          /* a stretched picture bleeds into the neighbours */
    damage_in_win(w, x0 - m, top_h(w) + y0 - m, x1 - x0 + 2 * m, y1 - y0 + 2 * m);
}

/* The same for rows of a buffer that lies on the screen pixel for pixel: x0.. are pixels of the buffer */
static void damage_pixels(const struct win *w, int x0, int y0, int x1, int y1)
{
    const struct wgeo g = geo(w);
    damage_in_win_real(w, (struct display_rect){ g.x + x0, g.y + g.top + y0, g.x + x1, g.y + g.top + y1 });
}

/* Damage what really changed in the presented part (pixels of the buffer) of an unobscured window: the rows
 * that differ from the scene, and the last rows of the window, which lie under the border and the rounded
 * corners and cannot be compared. Rows outside the screen cannot be seen. */
static void damage_rows(const struct win *w, int x0, int y0, int x1, int y1)
{
    const struct wgeo g = geo(w);
    int ox = g.x, oy = g.y + g.top, bw = w->surf.w, bh = w->surf.h;
    if ((PAL(LINE) >> 24) != 255) { damage_pixels(w, x0, y0, x1, y1); return; }
    /* the frame's border (1 px, opaque) lies over the first and last column and the last row */
    int edge = is_bottom(w) || w->full ? 0 : ui_pct == 100 ? 1 : gfx_line_px(1, ui_pct);    /* the bottom window and a full screen one have no border */
    int radius = PX(win_radius(w));
    int cx0 = x0 < edge ? edge : x0, cx1 = x1 > bw - edge ? bw - edge : x1;
    if (ox + cx0 < 0) cx0 = -ox;                            /* the columns on the screen */
    if (ox + cx1 > screen_w) cx1 = screen_w - ox;
    if (cx1 <= cx0) return;
    int exact = bh - (radius ? radius : edge);              /* rows from here on are not plain copies */
    /* Frameless: the first row lies under the border, and with rounded corners the first RADIUS rows are no
     * plain copies either. As at the bottom, what was presented of them is damaged without comparing. */
    int top = title_h(w) ? 0 : (radius ? radius : edge);
    if (y0 < top) { damage_pixels(w, x0, y0, x1, y1 < top ? y1 : top); y0 = top; }
    if (y1 > exact) { damage_pixels(w, x0, y0 > exact ? y0 : exact, x1, y1); y1 = exact; }
#define ROW_SAME(y) (oy + (y) >= screen_h || px_same(&scene.px[(oy + (y)) * scene.stride + ox + cx0], &w->px[(y) * bw + cx0], cx1 - cx0))
    while (y1 > y0 && ROW_SAME(y1 - 1)) y1--;
    for (int bands = 0; y0 < y1; bands++) {                 /* bands of changed rows (a line of text here, a status line there) */
        while (y0 < y1 && ROW_SAME(y0)) y0++;
        int end = y0, same = 0;
        for (int y = y0; y < y1 && same < BAND_GAP; y++) {
            if (ROW_SAME(y)) same++; else { same = 0; end = y + 1; }
        }
        if (bands == MAX_BANDS - 1) end = y1;               /* the last one takes all that is left */
        damage_pixels(w, x0, y0, x1, end);
        y0 = end;
    }
#undef ROW_SAME
}

/* What an app presented (logical) as pixels of its buffer; false: nothing */
static bool buffer_rect(const struct win *w, int *x0, int *y0, int *x1, int *y1)
{
    if (ui_pct == 100) return true;
    struct winscale_rect r;
    if (!winscale_damage(*x0, *y0, *x1 - *x0, *y1 - *y0, ui_pct, w->surf.w, w->surf.h, &r)) return false;
    *x0 = r.x0; *y0 = r.y0; *x1 = r.x1; *y1 = r.y1;
    return true;
}

static void damage_changed(const struct win *w, int x0, int y0, int x1, int y1)
{
    if (!shown_1to1(w)) { damage_client(w, x0, y0, x1, y1); return; }       /* nothing to compare with */
    if (!buffer_rect(w, &x0, &y0, &x1, &y1)) return;
    gpu_pull(w, (struct display_rect){ x0, y0, x1, y1 });
    const int th = PX(TITLE_H);
    if (tabbed(w) && y0 < th) {             /* of the bar's rows only the strip is the app's */
        int left = PX(TABS_X), right = PX(TABS_X + strip_w(w));
        int a = x0 > left ? x0 : left, b = x1 < right ? x1 : right;
        int line = ui_pct == 100 ? UI_DS_BORDER : gfx_line_px(UI_DS_BORDER, ui_pct);
        int first = y0 < line ? line : y0;                  /* under the border: never seen */
        int end = y1 < th ? y1 : th;
        if (b > a && end > first) damage_rows(w, a, first, b, end);
        y0 = th;
    }
    if (y1 > y0) damage_rows(w, x0, y0, x1, y1);
}

/* ---- frame answers (include/win.h, win_request_frame; docs/graphics/frame-timing.md) ----
 * A request goes: asked, collected (its present is taken for the next frame), sent (that frame is on its way),
 * answered. All with the lock held. With no request pending this costs a look at every window's state. */
enum { VIA_NONE, VIA_SYNC, VIA_DISPLAY, VIA_COMPOSER };
static int shown_via;                   /* where show() put the last frame, and its number there */
static uint32_t shown_mark;
#ifdef C3_TESTS
static volatile uint32_t test_turns, test_wakes;
static volatile int test_fault;
static uint32_t test_early;
uint32_t win_test_early_answers(void) { return test_early; }
static void server_wake(void) { test_wakes++; gui_wake(); }
#else
static void server_wake(void) { gui_wake(); }
#endif

static bool covered(const struct win *w, int at);

/* Nothing of the window can be seen now */
static bool win_hidden(const struct win *w)
{
    if (w->minimized || session_shield()) return true;
    int at = 0;
    while (at < norder && order[at] != w->id) at++;
    return covered(w, at);
}

static void frame_answer(struct win *w, uint8_t answer, uint64_t when_us)
{
    trace_event(TR_FRAME, (uint32_t)w->id, answer);
    fr_finish(&w->fr, answer, when_us, now_ms());
    wake_waiters(w);
}

/* The task sleeps as in win_wait_any, on its own semaphore, so that it takes no wake-up from the app's
 * win_wait on the same window; an event wakes it too, and it looks again. */
int win_frame_taken(int id, int serial, uint32_t wait_us)
{
    uint64_t until = wait_us ? platform_time_us() + wait_us : 0;
    int t = current_task->id;
    for (;;) {
        rmutex_lock(&lock);
        struct win *w = by_id(id);
        if (!w) { rmutex_unlock(&lock); return -1; }
        irq_state_t f = arch_irq_save();        /* as fr_ask(), from an app's task */
        int r = fr_claim(&w->fr, (uint32_t)serial);
        arch_irq_restore(f);
        int k = r || !until ? -1 : free_place(w);
        if (k < 0) { rmutex_unlock(&lock); return r; }
        sem_init(&any_wake[t], 0);
        any_posted[t] = false;
        w->waiter[k].id = t;
        w->waiter[k].serial = current_task->serial;
        w->waiter[k].any = true;
        rmutex_unlock(&lock);
        bool got = sem_wait_until(&any_wake[t], until);
        rmutex_lock(&lock);
        w = by_id_or_closed(id);
        if (w && w->waiter[k].id == t && w->waiter[k].serial == current_task->serial) w->waiter[k].id = 0;
        rmutex_unlock(&lock);
        if (!got) until = 0;                    /* one last look */
    }
}

static void frame_collect(struct win *w)
{
    if (!gpuwin_waits(&w->gpu) && w->fr.state == FR_ASKED && !win_hidden(w)) fr_collect(&w->fr);
}

/* A frame went out by shown_via: the collected requests are on it */
static void frames_sent(void)
{
#ifdef C3_TESTS
    for_each_win(w)
        if (shown_via != VIA_NONE && ndmg && w->fr.state == FR_COLLECTED) test_early++;     /* not on that frame */
#endif
    for_each_win(w) {
        if (shown_via == VIA_NONE || w->fr.state != FR_COLLECTED) continue;
        if (win_hidden(w)) { fr_hide(&w->fr); continue; }
        fr_sent(&w->fr, (uint8_t)shown_via, shown_mark);
        if (shown_via == VIA_SYNC) frame_answer(w, WIN_FRAME_ESTIMATED, platform_time_us());
    }
}

/* A frame turn with nothing to draw: what was presented changed no pixel, so it is on the screen */
static bool frames_unchanged(void)
{
    bool any = false;
    for_each_win(w) {
        if (w->fr.state != FR_COLLECTED) continue;
        if (win_hidden(w)) { fr_hide(&w->fr); continue; }
        frame_answer(w, WIN_FRAME_ESTIMATED, platform_time_us());
        any = true;
    }
    return any;
}

/* Once a turn of the display server: which frames are out, and which requests have waited long enough */
static void frames_tick(void)
{
    for_each_win(w) {
        if (!fr_pending(&w->fr)) continue;
        if (w->fr.state == FR_SENT) {
            uint64_t when = 0;
            int out = w->fr.via == VIA_COMPOSER ? composer_presented(w->fr.mark, &when, server_wake)
                                                : disp->presented(w->fr.mark, &when, server_wake);
#ifdef C3_TESTS
            if (test_fault == 1) { out = -1; test_fault = 0; }
            else if (test_fault == 2) out = 0;
#endif
            if (out > 0) { frame_answer(w, WIN_FRAME_ESTIMATED, when); continue; }
            if (out < 0) { fr_unsent(&w->fr); scene_dirty = true; }       /* lost: draw again, it rides that */
        }
        if (gpuwin_waits(&w->gpu)) w->fr.since_ms = now_ms();       /* the GPU's time is not the screen's */
        else if (fr_expired(&w->fr, now_ms(), win_hidden(w))) frame_answer(w, WIN_FRAME_NOT_SHOWN, 0);
    }
}

#ifdef C3_TESTS
void win_test_minimize(int id)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) minimize_window(w);
    rmutex_unlock(&lock);
}

void win_test_restore(int id)
{
    rmutex_lock(&lock);
    if (by_id(id)) raise(id);
    rmutex_unlock(&lock);
}

void win_test_give_to_user(int id)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) w->uid = session_uid();
    rmutex_unlock(&lock);
}

void win_test_maximize(int id)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) toggle_maximize(w);
    rmutex_unlock(&lock);
}

int win_test_anims(void)
{
    static struct winanim_now now[ANIM_MAX];
    rmutex_lock(&lock);
    int n = winanim_list(now);
    rmutex_unlock(&lock);
    return n;
}

bool win_test_fullscreen(int id, bool on)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    bool ok = w != NULL;
    if (ok && on && !w->full) ok = !fullscreen_enter(w);
    else if (ok && !on && w->full) fullscreen_leave();
    rmutex_unlock(&lock);
    return ok;
}

void win_test_loop_stats(uint32_t *turns, uint32_t *wakes) { *turns = test_turns; *wakes = test_wakes; }

void win_test_frame_fault(int fault) { test_fault = fault; }

bool win_test_has_late_frames(void) { return disp && disp->presented; }

void win_test_key(int id, uint32_t key)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) push_event(w, &(struct win_event){ .type = WIN_EV_KEY, .down = 1, .key = key });
    rmutex_unlock(&lock);
}
#endif

/* A GPU picture whose fence has signalled becomes the window's: from here on as if the app had presented that
 * part of its pixels. True: it still waits. */
static bool gpu_collect(struct win *w)
{
    struct display_rect r;
    irq_state_t f = arch_irq_save();
    enum gpuwin_step step = gpuwin_collect(&w->gpu, &r);
    if (step == GPUWIN_SHOWN && r.x0 < r.x1 && r.y0 < r.y1)
        mark_dirty(w, r.x0 * w->w / w->surf.w, r.y0 * w->h / w->surf.h, (r.x1 * w->w + w->surf.w - 1) / w->surf.w,
                   (r.y1 * w->h + w->surf.h - 1) / w->surf.h);
    if (step == GPUWIN_FAILED && w->lifting) w->lifted_at = w->presents;
    arch_irq_restore(f);
    if (step == GPUWIN_FAILED && fr_pending(&w->fr)) frame_answer(w, WIN_FRAME_NOT_SHOWN, 0);
    return step == GPUWIN_WAITS;
}

int win_gpu_detach(int id, int slot)
{
    int r = WIN_BUF_GONE;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w && (slot < -1 || slot >= WIN_GPU_SLOTS || (slot >= 0 && !w->gpu.buf[slot].bo))) r = WIN_BUF_BAD;
    else if (w) {
        bool waited = gpuwin_waits(&w->gpu), shown = gpuwin_front(&w->gpu) != NULL;
        if (shown && (slot < 0 || slot == w->gpu.front.slot)) gpu_pull_all(w);
        gpu_let_go(w, slot);
        if (shown && !gpuwin_front(&w->gpu) && !w->minimized) damage_win(w);
        if (waited && !gpuwin_waits(&w->gpu) && fr_pending(&w->fr)) frame_answer(w, WIN_FRAME_NOT_SHOWN, 0);
        r = 0;
    }
    unlock_and_wake();
    return r;
}

/* What apps presented since the last frame. Returns true if any of it has to be drawn. */
static bool collect_presents(void)
{
    uint32_t before = ndamage;
    gpu_waiting = true;             /* before the looks: a fence that signals after one of them wakes the loop */
    bool waiting = false;
    for_each_win(w) {
        if (gpuwin_waits(&w->gpu)) waiting |= gpu_collect(w);
        /* A look without the lock: an idle window costs nothing, and what comes now is seen on the next turn */
        if ((!w->pdirty && !w->flip_due && !w->stand && w->fr.state != FR_ASKED)) continue;
        /* In one section with what was presented: the swap an app asked for is made before anything looks at
         * the window, also while it is held, hidden or minimised */
        irq_state_t f = arch_irq_save();
        bool swapped = buffers_swap(w);
        bool dirty = w->pdirty, asked = w->fr.state == FR_ASKED;
        int x0 = w->px0, y0 = w->py0, x1 = w->px1, y1 = w->py1;
        bool held = w->stand != NULL;
        /* the first frame of the new size (old_px gone: the app has fetched it), or it took too long */
        bool drop = held && ((dirty && !w->old_px) || (int32_t)(millis() - w->stand_until) >= 0);
        if (!held || drop) w->pdirty = false;   /* else what is presented is not on the screen yet */
        arch_irq_restore(f);
        if (swapped) {
            /* a mark taken back has ended once a later frame is the front: it does not come back at the next swap */
            if (w->lifting && w->presents != w->lifted_at) w->lifting = false;
            back_scrub(w);                      /* a copy of the whole window: not with interrupts off */
        }
        if (held) {
            if (drop) {
                if (dirty) tabs_apply(w);
                stand_drop(w);
                if (!w->minimized) { damage_win(w); ndamage++; }
                frame_collect(w);
            }
            continue;                       /* what is presented meanwhile is not on the screen */
        }
        if (asked) frame_collect(w);        /* also one that was hidden when it asked, and is not any more */
        if (!dirty) continue;
        tabs_apply(w);
        if (x1 > w->w) x1 = w->w;                           /* the window may have been resized since */
        if (y1 > w->h) y1 = w->h;
        if (w->minimized || x1 <= x0 || y1 <= y0) continue;
        if (winswitch_panel()) continue;                    /* no window is on the screen */
        int idx = norder;
        for (int k = 0; k < norder; k++) if (order[k] == w->id) idx = k;
        struct winlayer *p = layered ? winlayers_find(w->id) : NULL;
        if (p && p->w == geo(w).w && p->h == geo(w).h) picture_sync(w, p, x0, y0, x1, y1);
        else if (!layered && !direct && scene_shown && !scene_dirty && win_unobscured(w, idx))
            damage_changed(w, x0, y0, x1, y1);
        else damage_client(w, x0, y0, x1, y1);
    }
    irq_state_t f = arch_irq_save();
    if (!waiting && !present_waiting) gpu_waiting = false;      /* present_waiting: an app has presented meanwhile */
    arch_irq_restore(f);
    return ndamage != before;
}

/* What follows the pointer without a click: the bar's buttons and the buttons in a window's title bar */
static void hover_damage(void)
{
    static int px = -1, py = -1;
    if (full_id < 0 && (my < PANEL_H || (py >= 0 && py < PANEL_H))) damage(0, 0, GUI_W, PANEL_H);
    dock_hover();
    for_each_win(w) {
        if (w->minimized) continue;
        int th = title_h(w);
        bool was = px >= w->x && px < w->x + w->w && py >= w->y && py < w->y + th;
        bool is = mx >= w->x && mx < w->x + w->w && my >= w->y && my < w->y + th;
        if (was || is) damage_in_win(w, 0, 0, w->w, th);
    }
    px = mx; py = my;
}

/* Is a window shown that covers the whole screen (WIN_F_COVER)? The top bar is then neither drawn nor clickable. */
static bool screen_covered(void)
{
    for (int i = 0; i < norder; i++) {
        const struct win *w = by_id(order[i]);
        if (w && !w->minimized && w->flags & WIN_F_COVER) return true;
    }
    return false;
}

/* gfx_clip_base() and gfx_clip() for a rectangle of the scene in real pixels */
static void scene_clip_base(struct display_rect r)
{
    const int scale = scene.scale;
    scene.scale = 0;
    gfx_clip_base(&scene, r.x0, r.y0, r.x1, r.y1);
    scene.scale = scale;
}
static void scene_clip(struct display_rect r)
{
    const int scale = scene.scale;
    scene.scale = 0;
    gfx_clip(&scene, r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
    scene.scale = scale;
}

/* The logical screen can end one real column or row short of the screen: repeat the last one there, inside 'r'
 * and the clip */
static void scene_smear(struct display_rect r)
{
    int w = PX(log_w), h = PX(log_h);
    if (w >= screen_w && h >= screen_h) return;
    if (!rect_clip(&r, (struct display_rect){ scene.cx0, scene.cy0, scene.cx1, scene.cy1 })) return;
    for (int y = r.y0; y < r.y1 && y < h; y++)
        for (int x = r.x0 > w ? r.x0 : w; x < r.x1; x++) scene.px[y * scene.stride + x] = scene.px[y * scene.stride + w - 1];
    for (int y = r.y0 > h ? r.y0 : h; y < r.y1; y++)
        memcpy(&scene.px[y * scene.stride + r.x0], &scene.px[(h - 1) * scene.stride + r.x0], (size_t)(r.x1 - r.x0) * 4);
}

/* Mark the windows from order[start] up that the ones in front cover entirely within r. Only the opaque parts
 * of a few front windows are held against each, so the cost does not grow with the square of their number; a
 * window that is missed is drawn and painted over. */
#define OCCLUDERS 16
static void mark_hidden(int start, struct display_rect r)
{
    struct display_rect front[OCCLUDERS];
    int nfront = 0;
    for (int i = norder - 1; i >= start; i--) {
        struct win *w = by_id(order[i]);
        if (!w || w->minimized || drawn_as_layer(w)) continue;
        struct display_rect b = win_bounds(w);
        w->hidden = false;
        if (!rect_clip(&b, r)) continue;
        for (int k = 0; k < nfront && !w->hidden; k++) w->hidden = rect_inside(b, front[k]);
        struct display_rect c = win_core(w);
        if (!w->hidden && nfront < OCCLUDERS && rect_clip(&c, r)) front[nfront++] = c;
    }
}

/* Redraw rectangle r of the scene from window order[start] up; bg: the desktop shows in r */
static void draw_from(int start, struct display_rect r, bool bg)
{
    uint64_t t0 = platform_time_us(), t1;
    scene_clip_base(r);
    if (bg) gfx_fill_real(&scene, r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0, DS(DESKTOP));    /* the desktop is one flat color */
    t1 = platform_time_us(); guiperf_part(GP_WALLPAPER, (uint32_t)(t1 - t0)); t0 = t1;
    mark_hidden(start, r);
    /* moving windows are drawn here where the composer has no layer for them: in its CPU areas, or without it */
    bool blend = (blend_moving || !apart) && winanim_active();
    for (int i = start; i <= norder; i++) {
        if (blend) closed_blend(i, r);
        struct win *w = i < norder ? by_id(order[i]) : NULL;
        if (!w) continue;
        if (blend && winanim_running(w->id)) { running_blend(w->id, r); continue; }
        if (w->minimized || drawn_as_layer(w)) continue;
        struct display_rect b = win_bounds(w);
        if (!rect_clip(&b, r)) continue;
        if (w->hidden) continue;                            /* a window in front covers all of it here */
        struct display_rect c = win_core(w);
        /* nor the body color under the client pixels (at 100 %: elsewhere the frame is drawn through a view) */
        if (ui_pct == 100) gfx_fill_hole(&scene, c.x0, w->y + (tabbed(w) ? TITLE_H : top_h(w)), c.x1, c.y1);
        draw_window(&scene, w, w->id == focus_id);
        scene_smear(win_bounds(w));             /* nothing to do where the logical screen is the whole one */
        gfx_fill_hole(NULL, 0, 0, 0, 0);
    }
    t1 = platform_time_us(); guiperf_part(GP_WINDOWS, (uint32_t)(t1 - t0)); t0 = t1;
    if (on_bar(0) && r.y0 < PX(PANEL_H)) draw_bar();
    draw_dock(&scene);
    ending_draw(&scene, dark, mx, my);                      /* above every window, below menus */
    draw_popup();
    clippop_draw(&scene, dark);
    gfx_clip_base(NULL, 0, 0, 0, 0);
    guiperf_part(GP_BAR, (uint32_t)(platform_time_us() - t0));
}

/* Redraw r. Where the opaque part of a window covers r, nothing behind that window is drawn: r is split
 * into the covered part and up to four parts around it. */
static void compose_rect(struct display_rect r, int depth)
{
    if (r.x1 <= r.x0 || r.y1 <= r.y0) return;
    for (int i = norder - 1; i >= 0; i--) {
        struct win *w = by_id(order[i]);
        if (!w || w->minimized || drawn_as_layer(w)) continue;      /* a moving window hides nothing */
        struct display_rect c = win_core(w);
        if (!rect_clip(&c, r)) continue;
        if (rect_inside(r, c)) { draw_from(i, r, false); return; }
        if (depth < 3 && rect_area(c) * 4 >= rect_area(r)) {
            compose_rect((struct display_rect){ r.x0, r.y0, r.x1, c.y0 }, depth + 1);
            compose_rect((struct display_rect){ r.x0, c.y1, r.x1, r.y1 }, depth + 1);
            compose_rect((struct display_rect){ r.x0, c.y0, c.x0, c.y1 }, depth + 1);
            compose_rect((struct display_rect){ c.x1, c.y0, r.x1, c.y1 }, depth + 1);
            draw_from(i, c, false);
            return;
        }
    }
    draw_from(0, r, true);
}

/* All of the scene again, with the moving windows left to the composer ('moving_apart') or drawn like the others.
 * Only while the desktop is up and no popup is open. */
static void scene_redraw(bool moving_apart)
{
    bool was = apart;
    apart = moving_apart;
    dock_prepare();
    compose_rect((struct display_rect){ 0, 0, screen_w, screen_h }, 0);
    apart = was;
}

/* ---- what goes to the screen ----
 * The scene holds the windows, bar and popups and nothing else: screenshots read it, and presented window
 * pixels are compared with it. Two layers lie above it on the screen, the notification overlay (gui/notify.c)
 * and on top of that the pointer (unless the display has a hardware cursor). show() paints them into the
 * scene for the duration of the frame's one present() call and then puts the saved pixels back, so they never
 * stay in the scene, and the display gets finished pixels (no flicker where it shows its buffer directly). */
#define HINT_LAYER  NOTIFY_OVERLAY_RECTS         /* the line of a window that just became full screen */
#define SIGNS_LAYER (NOTIFY_OVERLAY_RECTS + 1)   /* the privacy signs over a full screen window */
#define PLATE_LAYER (NOTIFY_OVERLAY_RECTS + 2)   /* what is being dragged (gui/dnd.c) */
#define PTR_LAYER   (NOTIFY_OVERLAY_RECTS + 3)
#define NLAYERS     (NOTIFY_OVERLAY_RECTS + 4)   /* the overlay's rectangles, the line, the signs, the plate and
                                                    the pointer */

static int cur_x = -100, cur_y = -100;          /* the hot spot of the pointer on the screen (gui/cursor.h) */
static bool hw_cursor;                          /* the display draws the pointer itself */
static struct display_rect ov[NOTIFY_OVERLAY_RECTS];    /* what the overlay covers on the screen */
static int nov;
static uint32_t *under;                         /* scene pixels saved while the layers are painted over them */
static size_t under_cap;                        /* in pixels */
/* 'under' holds at most the bell, the panel and the pointer: about 600 KB with a full history panel. It has
 * UNDER_KEEP pixels from the start (bell, toast, pointer), is made larger when the overlay is laid out larger
 * and is given back once that is over. Nothing is allocated while a frame is shown. */
#define UNDER_KEEP (32 * 1024)

static void under_fit(size_t need)          /* pixels */
{
    size_t cap = need > UNDER_KEEP ? need : UNDER_KEEP;
    if (cap == under_cap) return;
    uint32_t *p = kmalloc_owner(cap * 4, OWNER_KERNEL);
    if (!p) return;                         /* show() then leaves the layers out if they do not fit */
    kfree(under);
    under = p;
    under_cap = cap;
}

static struct win *pointed_window(void);
static struct win *grip_at(int x, int y, int *edges);
static bool trusted_shown(void);

static int resize_shape(int e)
{
    if (!(e & (EDGE_T | EDGE_B))) return WIN_CURSOR_RESIZE_EW;
    if (!(e & (EDGE_L | EDGE_R))) return WIN_CURSOR_RESIZE_NS;
    return !(e & EDGE_L) == !(e & EDGE_T) ? WIN_CURSOR_RESIZE_NWSE : WIN_CURSOR_RESIZE_NESW;
}

/* The shape to show now. The system's screens keep their arrow; a resize shape over a grab area and for the
 * whole resize; over the content of a window what its app asked for (win_set_cursor), nowhere else. */
static int pointer_shape(void)
{
    if (session_shield() || gui_trusted_prompt_showing() || trusted_shown() || winswitch_panel()) return WIN_CURSOR_DEFAULT;
    if (lock_id >= 0 || (pointer_hidden && millis() - real_move_ms >= FS_GRACE_MS)) return CURSOR_HIDDEN;
    /* a drag: the arrow where a release would drop (the plate's word says what it does), else "not allowed" */
    if (dnd_active()) return dnd_pointer_refuses(millis()) ? WIN_CURSOR_NOT_ALLOWED : WIN_CURSOR_DEFAULT;
    if (rs.id >= 0) return resize_shape(rs.edges);
    if (drag_id >= 0) return WIN_CURSOR_DEFAULT;                    /* a window dragged by its title bar */
    bool covered = note_at(mx, my);
    if (!mbuttons && !covered) {
        int e = 0;
        if (grip_at(mx, my, &e)) return resize_shape(e);
    }
    int shape = WIN_CURSOR_DEFAULT;
    const struct win *w = pointed_window();      /* not under the dock, a popup or a privacy sign */
    /* while a button is held, only the window it was pressed in */
    if (w && (grab_id < 0 || w->id == grab_id)) shape = w->cursor;
    if (shape == WIN_CURSOR_DEFAULT && launching.pid) {
        if (millis() - launching.at < LAUNCH_SHOW_MS) shape = WIN_CURSOR_PROGRESS;
        else launching.pid = 0;
    }
    return shape;
}

/* The pointer on the screen is not where, or not what, it should be */
static bool cursor_stale(void) { return cur_x != rmx || cur_y != rmy || cursor_due(pointer_shape(), millis()); }

/* The pixels the pointer takes on the screen */
static struct display_rect pointer_area(void) { return cursor_area(cur_x, cur_y, screen_w, screen_h); }
/* The drag's plate beside the pointer, real; false without a drag */
static bool plate_at(struct display_rect *out)
{
    if (!dnd_plate_rect(UNPX(cur_x), UNPX(cur_y), out)) return false;
    *out = real_rect(*out);
    return true;
}

#ifdef C3_TESTS
int win_test_screen_differs(void)
{
    if (!vgpu_display_read || !disp || disp->mode.pitch != screen_w * 4 || direct) return -1;
    size_t bytes = (size_t)screen_w * screen_h * 4;
    uint32_t *got = screen_alloc(bytes);
    if (!got) return -1;
    int n = -1;
    rmutex_lock(&lock);
    if (!vgpu_display_read(got)) {
        n = 0;
        struct display_rect pointer = hw_cursor ? (struct display_rect){ 0, 0, 0, 0 } : pointer_area();
        for (int y = 0; y < screen_h; y++)
            for (int x = 0; x < screen_w; x++) {
                if (!((got[y * screen_w + x] ^ scene.px[y * scene.stride + x]) & 0xffffff)) continue;
                bool layer = x >= pointer.x0 && x < pointer.x1 && y >= pointer.y0 && y < pointer.y1;
                for (int i = 0; i < nov; i++) layer |= x >= ov[i].x0 && x < ov[i].x1 && y >= ov[i].y0 && y < ov[i].y1;
                n += !layer;
            }
    }
    rmutex_unlock(&lock);
    screen_free(got, bytes);
    return n;
}
#endif

/* Copy a rectangle of the scene to 'buf' (save) or back */
static uint32_t *under_copy(uint32_t *buf, struct display_rect r, bool save)
{
    size_t bytes = (size_t)(r.x1 - r.x0) * 4;
    for (int y = r.y0; y < r.y1; y++, buf += r.x1 - r.x0) {
        uint32_t *row = &scene.px[y * scene.stride + r.x0];
        if (save) memcpy(buf, row, bytes); else memcpy(row, buf, bytes);
    }
    return buf;
}

/* ---- layers of a transition (docs/graphics/gpu-compositor.md) ---- */
/* bar, dock, two popups, pointer, drag plate, hint, signs: 8; the overlay; the corners of the window layers */
#define CPU_AREAS_MAX (8 + NOTIFY_OVERLAY_RECTS + 4 * WINLAYERS_MAX)
#define TRANSITION_LAYERS (WINLAYERS_MAX + ANIM_MAX + CPU_AREAS_MAX)
_Static_assert(TRANSITION_LAYERS < COMPOSE_LAYERS_MAX, "the composer takes too few layers");

static struct composer_layer cover(int x, int y, int w, int h, int radius)
{
    return (struct composer_layer){ .x = x, .y = y, .dw = w, .dh = h, .opacity = 255, .radius = radius };
}

static struct composer_layer cover_rect(struct display_rect r)
{
    return cover(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0, 0);
}

/* Bring the pictures of the moving windows that still live up to date */
static void moving_pictures(void)
{
    struct winanim_now now[ANIM_MAX];
    int count = winanim_list(now);
    for (int k = 0; k < count; k++) {
        const struct winanim_pic *pic = &now[k].pic;
        struct win *w = by_id(now[k].id);
        for (int i = 0; i < ANIM_MAX && w; i++)
            if (moving[i].id == now[k].id && moving[i].live && pic->px && geo(w).w == pic->w && geo(w).h == pic->h)
                draw_picture(w, pic);
    }
}

static int moving_radius(const struct winanim_now *t)
{
    for (int i = 0; i < ANIM_MAX; i++)
        if (moving[i].id == t->id && t->pic.px) return moving[i].radius * t->pose.w / t->pic.w;
    return 0;
}

/* One moving window as a layer */
static bool moving_layer(const struct winanim_now *t, struct composer_layer *out)
{
    const struct winanim_pic *pic = &t->pic;
    if (!pic->px) return false;
    *out = (struct composer_layer){ .px = pic->px, .w = pic->w, .h = pic->h, .ax = pic->x, .ay = pic->y,
                                    .x = t->pose.x, .y = t->pose.y, .dw = t->pose.w, .dh = t->pose.h,
                                    .opacity = t->pose.alpha, .radius = moving_radius(t) };
    return true;
}

/* The CPU's version of moving_layer(), into rectangle r of the scene: what lies over or under a moving window in
 * a CPU area has the pixels the composer would give it */
static void moving_blend(const struct winanim_now *t, struct display_rect r)
{
    if (!t->pic.px) return;
    const int clip[4] = { r.x0, r.y0, r.x1, r.y1 };
    /* beside the composer's layers the pixels must be its own; alone, the CPU takes the cheaper way */
    (apart ? winlayers_blend : winlayers_zoom)(scene.px, scene.stride, clip, t->pic.px, t->pic.w, t->pic.h,
                    t->pose.x, t->pose.y, t->pose.w, t->pose.h, t->pose.alpha, moving_radius(t));
}

/* In compose order: the moving window 'id', and the closed ones whose place in the stack was before index 'at'
 * (at norder: all that lay higher), as transition_layers() orders them */
static void running_blend(int id, struct display_rect r)
{
    struct winanim_now now[ANIM_MAX];
    int count = winanim_list(now);
    for (int k = 0; k < count; k++)
        if (now[k].id == id) moving_blend(&now[k], r);
}

static void closed_blend(int at, struct display_rect r)
{
    struct winanim_now now[ANIM_MAX];
    int count = winanim_list(now);
    for (int k = 0; k < count; k++) {
        if (by_id(now[k].id)) continue;
        int was = INT32_MAX;
        for (int m = 0; m < ANIM_MAX; m++)
            if (moving[m].id == now[k].id) was = moving[m].at;
        if (was == at || (at == norder && was > norder)) moving_blend(&now[k], r);
    }
}

/* Everything draw_window() reads besides the client pixels, hashed; never 0 */
static uint32_t picture_key(const struct win *w)
{
    int menu = pop.kind == P_WINMENU && pop.win_id == w->id ? pop.idx + 1 : 0;
    bool hover = w->id == focus_id && tb_button(w, mx, my) >= 0;
    const uint32_t part[] = { w->id == focus_id, hover, (uint32_t)menu, w->resizable, w->maxed, w->flags,
                              w->menu_hash, (uint32_t)top_h(w), (uint32_t)strip_w(w), dark, (uint32_t)accent_idx, accent,
                              (uint32_t)ui_pct, (uint32_t)w->surf.w,
                              w->gen, (uint32_t)(uintptr_t)w->stand, w->gpu.apart };     /* not px: a swap changes it */
    uint32_t h = 2166136261u;                                   /* FNV-1a */
    for (size_t i = 0; i < sizeof(part) / sizeof(part[0]); i++) h = (h ^ part[i]) * 16777619u;
    for (const char *c = w->title; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
    return h ? h : 1;
}

/* The whole picture of a window, with square corners, into its place */
#ifdef C3_TESTS
static uint32_t test_pictures;
uint32_t win_test_picture_draws(void) { return test_pictures; }
#endif
static void picture_draw(struct win *w, const struct winlayer *p)
{
#ifdef C3_TESTS
    test_pictures++;
#endif
    struct gfx_surface s;
    gfx_surface_init(&s, room.px + (size_t)p->y * room.w + p->x, p->w, p->h, room.w);
    gfx_set_scale(&s, ui_pct);
    int x = w->x, y = w->y, px = mx, py = my;
    w->x = w->y = 0;                        /* draw_window draws at the window's place, */
    mx -= x; my -= y;                       /* and marks the title bar buttons under the pointer */
    square_frames = true;
    draw_window(&s, w, w->id == focus_id);
    square_frames = false;
    w->x = x; w->y = y; mx = px; my = py;
    composer_room_changed(p->x, p->y, p->w, p->h);
}

static void picture_rows(struct win *w, struct winlayer *p, int x0, int x1, int y0, int y1);

/* The pixels of the client area that no border lies over */
static struct display_rect inside_border(const struct win *w)
{
    int edge = is_bottom(w) || w->full ? 0 : ui_pct == 100 ? UI_DS_BORDER : gfx_line_px(UI_DS_BORDER, ui_pct);
    int first_row = title_h(w) && !tabbed(w) ? 0 : edge;    /* with tabs the first row is under the border */
    return (struct display_rect){ edge, first_row, w->surf.w - edge, w->surf.h - edge };
}

/* picture_sync() of a window whose GPU picture is a layer of its own: only what is not under it is copied */
static void picture_around(struct win *w, struct winlayer *p, struct display_rect r)
{
    struct display_rect under = gpuwin_place(&w->gpu);
    if (!rect_clip(&under, r)) { picture_rows(w, p, r.x0, r.x1, r.y0, r.y1); return; }
    picture_rows(w, p, r.x0, r.x1, r.y0, under.y0);
    picture_rows(w, p, r.x0, r.x1, under.y1, r.y1);
    picture_rows(w, p, r.x0, under.x0, under.y0, under.y1);
    picture_rows(w, p, under.x1, r.x1, under.y0, under.y1);
    for (int i = 0; i < w->gpu.front.ncover; i++) {
        struct display_rect c = w->gpu.front.cover[i];
        if (rect_clip(&c, under)) picture_rows(w, p, c.x0, c.x1, c.y0, c.y1);
    }
    damage_pixels(w, under.x0, under.y0, under.x1, under.y1);
}

/* What an app presented (client coordinates): copy the rows that differ into the picture, and damage them.
 * Only what the border leaves: the pixels under it are not visible. */
static void picture_sync(struct win *w, struct winlayer *p, int x0, int y0, int x1, int y1)
{
    if (w->stand) return;                   /* the picture shows the stand-in until it is dropped */
    if ((PAL(LINE) >> 24) != 255) { picture_draw(w, p); damage_in_win(w, 0, 0, w->w, top_h(w) + w->h); return; }
    if (!shown_1to1(w)) {                   /* stretched: there are no rows to copy */
        picture_draw(w, p);
        damage_client(w, x0, y0, x1, y1);
        return;
    }
    if (!buffer_rect(w, &x0, &y0, &x1, &y1)) return;
    const int th = PX(TITLE_H);
    struct display_rect r = { x0, y0, x1, y1 };
    if (!rect_clip(&r, inside_border(w))) return;
    x0 = r.x0; y0 = r.y0; x1 = r.x1; y1 = r.y1;
    if (tabbed(w) && y0 < th) {             /* of the bar's rows only the strip is the app's */
        int left = PX(TABS_X), right = PX(TABS_X + strip_w(w));
        int a = x0 > left ? x0 : left, b = x1 < right ? x1 : right;
        if (b > a) picture_rows(w, p, a, b, y0, y1 < th ? y1 : th);
        y0 = th;
    }
    if (w->gpu.apart) picture_around(w, p, (struct display_rect){ x0, y0, x1, y1 });
    else picture_rows(w, p, x0, x1, y0, y1);
}

/* The changed rows of picture_sync, between columns x0 and x1. The composer copies them from the window's own
 * buffer, which it maps (docs/graphics/gpu-compositor.md, "Window pixels"); only when it cannot does the CPU copy the
 * rows that differ into the room. */
static void picture_rows(struct win *w, struct winlayer *p, int x0, int x1, int y0, int y1)
{
    if (x0 >= x1 || y0 >= y1) return;
    if (!w->gpu.apart) gpu_pull(w, (struct display_rect){ x0, y0, x1, y1 });
    int top = geo(w).top;
    const struct composer_copy c = { .px = w->px, .bytes = (uint64_t)w->surf.stride * (uint64_t)w->surf.h * 4,
                                     .stride = w->surf.stride, .sx = x0, .sy = y0, .w = x1 - x0, .h = y1 - y0,
                                     .x = p->x + x0, .y = p->y + top + y0 };
    if (composer_window_copy && composer_window_copy(&c)) {
        damage_pixels(w, x0, y0, x1, y1);
        return;
    }
    for (int y = y0; y < y1; ) {
        int first = y, end = y, same = 0, left = x1, right = x0;    /* a band of changed rows, and its columns */
        for (; y < y1 && same < BAND_GAP; y++) {
            uint32_t *to = room.px + (size_t)(p->y + top + y) * room.w + p->x;
            const uint32_t *from = &w->px[(size_t)y * w->surf.w];
            int l, r;       /* the second test: the app writes while this reads, and the row may be the same by now */
            if (px_same(to + x0, from + x0, x1 - x0) || !row_span(to, from, x0, x1, &l, &r)) {
                if (end == first) first = end = y + 1; else same++;
                continue;
            }
            memcpy(to + l, from + l, (size_t)(r - l) * 4);
            if (l < left) left = l;
            if (r > right) right = r;
            end = y + 1;
            same = 0;
        }
        if (end <= first) continue;
        composer_room_changed(p->x + left, p->y + top + first, right - left, end - first);
        damage_pixels(w, left, first, right, end);
    }
}

/* A window in front covers all of what of w is on the screen (for the frame answers) */
static bool covered(const struct win *w, int at)
{
    struct display_rect b = win_bounds(w);
    if (!rect_clip(&b, (struct display_rect){ 0, 0, screen_w, screen_h })) return true;
    for (int k = at + 1; k < norder; k++) {
        const struct win *f = by_id(order[k]);
        if (f && !f->minimized && !drawn_as_layer(f) && rect_inside(b, win_core(f))) return true;
    }
    return false;
}

static void layers_end(void)
{
    if (composer_windows_live) composer_windows_live(NULL, NULL, 0);
    if (composer_gpu_live) composer_gpu_live(NULL, 0);
    for_each_win(w) w->gpu.apart = false;
    if (composer_room_put) composer_room_put(&room);
    winlayers_reset(0, 0);
    shrink_since = 0;
}

/* The composer's window room as it is now; false: none. 'moved': it is another one, so every place is gone. */
static bool room_take(bool *moved)
{
    struct composer_room now;
    if (!composer_room_get || !composer_room_get(&now)) return false;
    if (now.hold == room.hold) composer_room_put(&now);
    else {
        composer_room_put(&room);
        room = now;
        winlayers_reset(room.w, room.h);
        *moved = true;
    }
    return true;
}

/* The fewest chunks of the room that hold all of 'want', -1: not even the cap does */
static int room_chunks(const struct winlayer *want, int n)
{
    for (int c = 0; c <= ROOM_CHUNKS; c++)
        if (winlayers_fits(want, n, room.w, c * ROOM_CHUNK)) return c;
    return -1;
}

/* Which of the windows in sight have the composer read their GPU picture: those it can read, as many as there are
 * layers for, the front ones first. The CPU copies the others. */
static void gpu_apart(struct win *const *seen, int n)
{
    if (!composer_gpu_live) return;
    struct composer_gpu live[COMPOSE_GPU_MAX];
    int shown = 0, m = 0, room = TRANSITION_LAYERS - ANIM_MAX - (CPU_AREAS_MAX - 4 * WINLAYERS_MAX) - 5 * n;
    for (int i = n - 1; i >= 0; i--) {
        struct gpuwin *g = &seen[i]->gpu;
        const struct gpuwin_buf *b = gpuwin_front(g);
        g->apart = false;
        if (!b) continue;
        int slots = 0;
        for (int k = 0; k < WIN_GPU_SLOTS; k++) {
            if (g->buf[k].bo && composer_gpu_refused(g->buf[k].id)) g->buf[k].refused = true;
            slots += g->buf[k].bo && !g->buf[k].refused;
        }
        if (b->refused || !composer_gpu_takes() || seen[i]->stand || !shown_1to1(seen[i]) ||
            (PAL(LINE) >> 24) != 255 || (tabbed(seen[i]) && g->front.y < PX(TITLE_H)) ||
            shown == COMPOSE_GPU_LAYERS || room < 1 + g->front.ncover || m + slots > COMPOSE_GPU_MAX) continue;
        room -= 1 + g->front.ncover;
        shown++;
        for (int k = 0; k < WIN_GPU_SLOTS; k++)         /* the others too: one of them is the next frame */
            if (g->buf[k].bo && !g->buf[k].refused)
                live[m++] = (struct composer_gpu){ .bo = g->buf[k].bo, .id = g->buf[k].id, .offset = g->buf[k].offset };
        g->apart = true;
    }
    composer_gpu_live(live, m);
}

/* Give every window that can be seen a place and bring its picture up to date. The room grows when they do not
 * fit and shrinks when less than it has been enough for SHRINK_US. With more than WINLAYERS_MAX windows in
 * sight there are no window layers: the CPU composes. 'verify': anything may have changed, compare
 * the client pixels too. 'moved': the room is another one. False: no composer that takes window layers, or no
 * room, or too many windows. Only called while no frame is in flight. */
static bool layers_prepare(bool verify, bool *moved)
{
    if (!room_take(moved)) return false;
    struct win *seen[WINLAYERS_MAX];
    struct winlayer want[WINLAYERS_MAX];
    int n = 0;
    /* Front to back, held against the windows already seen: one that is covered by a covered window is
     * covered by what covers that one too */
    for (int i = norder - 1; i >= 0; i--) {
        struct win *w = by_id(order[i]);
        if (!w || w->minimized || drawn_as_layer(w)) continue;
        struct display_rect b = win_bounds(w);
        if (!rect_clip(&b, (struct display_rect){ 0, 0, screen_w, screen_h })) continue;
        bool covered = false;
        for (int k = 0; k < n && !covered; k++) covered = rect_inside(b, win_core(seen[k]));
        if (covered) continue;
        if (n == WINLAYERS_MAX) return false;
        seen[n++] = w;
    }
    /* back to front from here on; a trusted window covers but has no layer of its own */
    struct win *front[WINLAYERS_MAX];
    memcpy(front, seen, (size_t)n * sizeof(front[0]));
    int m = 0;
    for (int i = n - 1; i >= 0; i--) if (!front[i]->trusted) seen[m++] = front[i];
    n = 0;
    for (int i = 0; i < m; i++) want[n++] = (struct winlayer){ .id = seen[i]->id, .w = geo(seen[i]).w, .h = geo(seen[i]).h };
    int need = room_chunks(want, n), have = room.h / ROOM_CHUNK;
    if (need < 0) { composer_room_full(); return false; }
    bool grow = need > have, shrink = false;
    if (need >= have) shrink_since = 0;
    else if (!shrink_since) shrink_since = platform_time_us();
    else shrink = platform_time_us() - shrink_since >= SHRINK_US;
    if (grow || shrink) {
        if (composer_room_resize(need * ROOM_CHUNK)) {
            shrink_since = 0;
            if (!room_take(moved)) return false;
        } else if (grow) {
            composer_room_full();
            return false;
        } else {
            shrink_since = platform_time_us();                  /* no memory for the smaller one: later */
        }
    }
    for (int i = 0; i < WINLAYERS_MAX; i++) {                   /* hidden windows hold nothing */
        const struct winlayer *p = winlayers_at(i);
        if (!p) continue;
        int k = 0;
        while (k < n && (want[k].id != p->id || want[k].w != p->w || want[k].h != p->h)) k++;
        if (k == n) winlayers_drop(p->id);
    }
    bool fit = true;                                            /* places stay; if that fails, pack anew */
    for (int i = 0; i < n && fit; i++) fit = winlayers_place(want[i].id, want[i].w, want[i].h);
    if (!fit && !winlayers_pack(want, n, room.w, room.h)) { composer_room_full(); return false; }
    if (composer_windows_live) {                                /* the buffers the composer may read */
        const void *front[WINLAYERS_MAX], *back[WINLAYERS_MAX];
        for (int i = 0; i < n; i++) { front[i] = seen[i]->px; back[i] = seen[i]->back; }
        composer_windows_live(front, back, n);
    }
    gpu_apart(seen, n);
    for (int i = 0; i < n; i++) {
        struct winlayer *p = winlayers_find(seen[i]->id);
        uint32_t key = picture_key(seen[i]);
        if (p->drawn != key) { picture_draw(seen[i], p); p->drawn = key; }
        else if (verify && shown_1to1(seen[i])) picture_sync(seen[i], p, 0, 0, seen[i]->w, seen[i]->h);
        else if (verify) picture_draw(seen[i], p);
    }
    return true;
}

/* Where the CPU composes while every window is a layer: what blends with what lies under it, or is not a
 * window. Cut out of the scene and drawn over all window layers. Returns how many (at most CPU_AREAS_MAX). */
static int cpu_areas(struct display_rect *out, bool shield)
{
    const struct display_rect screen = { 0, 0, screen_w, screen_h };
    int n = 0;
    if (full_id < 0) out[n++] = real_of(0, 0, GUI_W, PANEL_H);
    if (dk.area.x1 > dk.area.x0) out[n++] = real_rect(dk.area);
    if (hint_on) out[n++] = real_rect(hint_rect());
    out[n++] = real_rect(signs_rect());            /* empty ones are left out below */
    if (pop.kind != P_NONE) {
        struct pop_geo g;
        popup_probe(&g);
        out[n++] = real_rect((struct display_rect){ g.x, g.y, g.x + g.w, g.y + g.h });
    }
    if (clippop_bounds(&out[n])) { out[n] = real_rect(out[n]); n++; }
    for (int i = 0; i < nov && i < NOTIFY_OVERLAY_RECTS && !shield; i++) out[n++] = ov[i];
    if (!hw_cursor) out[n++] = pointer_area();
    if (plate_at(&out[n])) n++;
    for (int i = 0; i < norder; i++) {
        const struct win *w = by_id(order[i]);
        if (!w || !winlayers_find(w->id)) continue;
        const struct wgeo f = geo(w);
        int r = PX(win_radius(w));
        for (int c = 0; c < 4 && r; c++) {
            int x = c & 1 ? f.x + f.w - r : f.x, y = c & 2 ? f.y + f.h - r : f.y;
            out[n++] = (struct display_rect){ x, y, x + r, y + r };
        }
    }
    int m = 0;
    for (int i = 0; i < n; i++) {
        struct display_rect c = out[i];
        if (rect_clip(&c, screen)) out[m++] = c;
    }
    return m;
}

/* Over the picture of a window in the room: the picture its GPU drew, and the room's again where the app's own
 * pixels cover that. Returns how many layers. */
static int gpu_layers(const struct win *w, const struct winlayer *p, struct composer_layer *out)
{
    const struct gpuwin_buf *b = gpuwin_front(&w->gpu);
    const struct display_rect place = gpuwin_place(&w->gpu);
    struct display_rect r = place;
    if (!b || !w->gpu.apart || !rect_clip(&r, inside_border(w))) return 0;
    const struct wgeo g = geo(w);
    int n = 0;
    out[n++] = (struct composer_layer){ .gpu = b->id, .stride = b->stride, .ax = r.x0 - place.x0, .ay = r.y0 - place.y0,
                                        .w = r.x1 - r.x0, .h = r.y1 - r.y0, .x = g.x + r.x0, .y = g.y + g.top + r.y0,
                                        .dw = r.x1 - r.x0, .dh = r.y1 - r.y0, .opacity = 255 };
    for (int i = 0; i < w->gpu.front.ncover; i++) {
        struct display_rect c = w->gpu.front.cover[i];
        if (!rect_clip(&c, r)) continue;
        out[n++] = (struct composer_layer){ .room = true, .ax = p->x + c.x0, .ay = p->y + g.top + c.y0,
                                            .w = c.x1 - c.x0, .h = c.y1 - c.y0, .x = g.x + c.x0, .y = g.y + g.top + c.y0,
                                            .dw = c.x1 - c.x0, .dh = c.y1 - c.y0, .opacity = 255 };
    }
    return n;
}

/* What the composer draws over its bottom layer, back to front. In a transition the bottom is the scene: each
 * moving window at its place in the stack and, cut out of the scene, everything above the lowest of them. With a
 * layer per window the bottom is the desktop colour: every window, then the CPU areas. Returns how many. */
static int transition_layers(struct composer_layer *out, const struct pop_geo *popup, bool shield)
{
    struct winanim_now now[ANIM_MAX];
    int count = apart ? winanim_list(now) : 0;
    if (!count && !layered) return 0;
    int n = 0;
    bool done[ANIM_MAX] = { false };
    for (int i = 0; i <= norder; i++) {
        /* closed windows are no longer in the stack: each comes where it was, the last ones on top */
        for (int k = 0; k < count; k++) {
            if (done[k] || by_id(now[k].id)) continue;
            int at = INT32_MAX;
            for (int m = 0; m < ANIM_MAX; m++)
                if (moving[m].id == now[k].id) at = moving[m].at;
            if (at > i && i < norder) continue;
            done[k] = true;
            if (moving_layer(&now[k], &out[n])) n++;
        }
        struct win *w = i < norder ? by_id(order[i]) : NULL;
        if (!w) continue;
        int k = 0;
        while (k < count && now[k].id != w->id) k++;
        const struct winlayer *p = layered ? winlayers_find(w->id) : NULL;
        if (k < count) {
            done[k] = true;
            if (moving_layer(&now[k], &out[n])) n++;
        } else if (p && p->w == geo(w).w && p->h == geo(w).h && !w->minimized) {
            out[n++] = (struct composer_layer){ .room = true, .w = p->w, .h = p->h, .ax = p->x, .ay = p->y,
                                                .x = PX(w->x), .y = PX(w->y), .dw = p->w, .dh = p->h, .opacity = 255 };
            n += gpu_layers(w, p, &out[n]);
        } else if (!layered && n && !w->minimized) {
            const struct wgeo f = geo(w);
            out[n++] = cover(f.x, f.y, f.w, f.h, PX(win_radius(w)));
        }
    }
    if (layered) {
        struct display_rect area[CPU_AREAS_MAX];
        int na = cpu_areas(area, shield);
        for (int i = 0; i < na; i++)
            out[n++] = cover(area[i].x0, area[i].y0, area[i].x1 - area[i].x0, area[i].y1 - area[i].y0, 0);
        return n;
    }
    if (!n) return 0;
    out[n++] = cover_rect(real_of(0, 0, GUI_W, PANEL_H));
    if (popup) out[n++] = cover_rect(real_of(popup->x, popup->y, popup->w, popup->h));
    struct display_rect clip;
    if (clippop_bounds(&clip)) out[n++] = cover_rect(real_rect(clip));
    for (int i = 0; i < nov && i < NOTIFY_OVERLAY_RECTS; i++)
        out[n++] = cover(ov[i].x0, ov[i].y0, ov[i].x1 - ov[i].x0, ov[i].y1 - ov[i].y0, 0);
    if (!hw_cursor) {                       /* painted into the scene for this frame */
        struct display_rect c = pointer_area();
        out[n++] = cover(c.x0, c.y0, c.x1 - c.x0, c.y1 - c.y0, 0);
    }
    return n;
}

/* Compose the CPU areas where 'r' changes them; 'out' gets one rectangle per area, returns how many */
static int compose_areas(const struct display_rect *r, int n, struct display_rect *out, bool shield)
{
    struct display_rect area[CPU_AREAS_MAX];
    int na = cpu_areas(area, shield), m = 0;
    for (int i = 0; i < na; i++) {
        bool on = false;
        for (int k = 0; k < n; k++) {
            struct display_rect c = area[i];
            if (!rect_clip(&c, r[k])) continue;
            out[m] = on ? rect_union(out[m], c) : c;
            on = true;
        }
        if (!on) continue;
        blend_moving = true;                    /* cut out over every layer: the moving windows are in it */
        compose_rect(out[m++], 0);
        blend_moving = false;
    }
    return m;
}

/* What the screen has not had, because it was being read when its frame was ready (try_present()): it goes out
 * with the next present, which the loop makes as soon as the driver says so. */
static struct display_rect owed;
static bool owes;

/* What the presents changed, for a display that keeps more than one buffer (include/display.h, buffer_age) */
static struct damage_history shown_history;

static void owe(const struct display_rect *r, int n)
{
    for (int i = 0; i < n; i++) {
        owed = owes ? rect_union(owed, r[i]) : r[i];
        owes = true;
    }
}

/* The part of the screen the drag's plate covers, empty without a drag */
static struct display_rect plate_area(void)
{
    struct display_rect r = { 0, 0, 0, 0 };
    plate_at(&r);
    return r;
}

/* The changed rectangles of one frame to the screen, with the layers that lie in them, in one present()
 * call: a driver that flips or waits for the vertical blank sees a whole frame. 'r' is clipped in place. */
static void show(struct display_rect *r, int n)
{
    const struct display_rect screen = { 0, 0, screen_w, screen_h };
    int m = 0;
    for (int i = 0; i < n; i++) {
        struct display_rect c = r[i];
        if (rect_clip(&c, screen)) r[m++] = c;          /* the overlay can reach past a small screen */
    }
    struct display_rect with_owed;
    if (owes) {                         /* one rectangle round all of it, so that the layers are painted there too */
        with_owed = owed;
        for (int i = 0; i < m; i++) with_owed = rect_union(with_owed, r[i]);
        r = &with_owed;
        m = 1;
    }
    if (!m) return;                                         /* present() takes n == 0 for the whole screen */
    bool shield = session_shield() || gui_trusted_prompt_showing();   /* no bell and no toast over these */
    bool secure = shield || trusted_shown();
    if ((layered && secure) || direct) { scene_dirty = true; return; }  /* the scene is not whole: the next frame is */

    /* A display that flips has buffers that miss earlier presents: their rectangles go along, so that the layers
     * are painted there too. In every mode: whatever presents from here must not leave an older picture, such as a
     * window's content beside the lock screen. 'fresh' is what this frame changes; it alone is remembered. */
    const struct display_rect *fresh = r;
    int nfresh = m;
    enum { AGED_MAX = MAX_DMG + 2 * NOTIFY_OVERLAY_RECTS + 3 };
    static struct display_rect aged[AGED_MAX + DH_FRAMES * DH_RECTS];           /* lock held */
    if (disp->buffer_age) {
        m = dh_with_missed(&shown_history, disp->buffer_age(), r, m, AGED_MAX, screen, aged);
        r = aged;
    }

    /* What the CPU has composed for this frame: with a layer per window only the areas that are cut out */
    static struct display_rect areas[CPU_AREAS_MAX];        /* the lock is held */
    const struct display_rect *drawn = r;
    int nd = m;
    if (!secure && apart) moving_pictures();
    if (layered) { nd = compose_areas(r, m, areas, shield); drawn = areas; }

    /* One area per layer: the box around what the rectangles cover of it. The rectangles may overlap, and
     * a layer pixel painted twice would be wrong (the pointer's shadow would darken twice). */
    struct display_rect part[NLAYERS];
    bool on[NLAYERS];
    /* a window over the whole screen, or the switcher's backdrop: no bell and no toast over it */
    bool covering = screen_covered() || winswitch_panel();
    size_t need = 0;
    for (int i = 0; i < NLAYERS; i++) {
        struct display_rect layer = i < nov && !shield && !covering ? ov[i] : i == HINT_LAYER && hint_on && !shield ? real_rect(hint_rect())
                                    : i == SIGNS_LAYER && !shield ? real_rect(signs_rect())
                                    : i == PLATE_LAYER && !shield ? plate_area()
                                    : i == PTR_LAYER && !hw_cursor ? pointer_area()
                                                                                    : (struct display_rect){ 0, 0, 0, 0 };
        on[i] = false;
        for (int k = 0; k < nd; k++) {
            struct display_rect c = layer;
            if (!rect_clip(&c, drawn[k])) continue;
            part[i] = on[i] ? rect_union(part[i], c) : c;
            on[i] = true;
        }
        if (on[i]) need += (size_t)rect_area(part[i]);
    }
    if (need > under_cap) memset(on, 0, sizeof(on));        /* no memory (under_fit): without the layers */
    uint32_t *buf = under;                                  /* save all before painting any: areas may overlap */
    for (int i = 0; i < NLAYERS; i++) if (on[i]) buf = under_copy(buf, part[i], true);

    const struct gfx_surface *counted = gfx_count_surf;
    gfx_count_surf = NULL;                                  /* guiperf counts what composing draws */
    for (int i = 0; i < NOTIFY_OVERLAY_RECTS; i++) if (on[i]) {
        scene_clip(part[i]);
        notify_draw(&scene);
        gfx_clip_reset(&scene);
    }
    if (on[HINT_LAYER]) {
        scene_clip(part[HINT_LAYER]);
        fs_hint_draw(&scene, GUI_W);
        gfx_clip_reset(&scene);
    }
    if (on[SIGNS_LAYER]) {
        struct privsign s[PRIV_KINDS];
        int count = full_signs(s);
        scene_clip(part[SIGNS_LAYER]);
        for (int i = 0; i < count; i++) privsign_draw(&scene, &s[i], 0);
        gfx_clip_reset(&scene);
    }
    if (on[PLATE_LAYER]) {
        scene_clip(part[PLATE_LAYER]);
        dnd_plate_draw(&scene, UNPX(cur_x), UNPX(cur_y), dark);
        gfx_clip_reset(&scene);
    }
    if (on[PTR_LAYER]) cursor_paint(&scene, cur_x, cur_y, part[PTR_LAYER]);
    gfx_count_surf = counted;

    if (splash_screen_lock()) {                             /* not over the shutdown screen */
        static struct composer_layer layers[TRANSITION_LAYERS];     /* the lock is held */
        struct pop_geo pg;
        int nl = 0;
        if (!secure) {
            bool popped = pop.kind != P_NONE && winanim_active();
            if (popped) popup_probe(&pg);
            nl = transition_layers(layers, popped ? &pg : NULL, shield);
        }
        const struct composer_frame frame = { .scene = scene.px, .pitch = scene.stride * 4, .damage = fresh,
                                              .n_damage = nfresh, .changed = drawn, .n_changed = nd,
                                              .history = &shown_history, .wake = server_wake,
                                              .layers = layers, .n_layers = nl, .partial = layered,
                                              .desktop = DS(DESKTOP), .secure = secure };
        enum composer_taken taken = composer_take ? composer_take(disp, &frame) : COMPOSER_NOT;
        if (taken == COMPOSER_TAKEN) {
            owes = false;                   /* the composer's buffer replaces the screen */
            shown_via = VIA_COMPOSER;
            shown_mark = composer_mark();
        } else if (taken != COMPOSER_DROPPED) {
            const struct display_rect *part = r;
            int parts = m;
            if (taken == COMPOSER_PRESENT_ALL) { part = fresh = &screen; parts = nfresh = 1; }
            bool out = true;
            if (disp->try_present) out = disp->try_present(scene.px, scene.stride * 4, part, parts, server_wake);
            else disp->present(scene.px, scene.stride * 4, part, parts);
            if (out) {
                owes = false;
                dh_record(&shown_history, fresh, nfresh);
                shown_via = disp->presented ? VIA_DISPLAY : VIA_SYNC;
                shown_mark = disp->mark ? disp->mark() : 0;
            } else owe(fresh, nfresh);      /* never waited for: the requests stay where they are */
        }
        splash_screen_unlock();
    }

    buf = under;
    for (int i = 0; i < NLAYERS; i++) if (on[i]) buf = under_copy(buf, part[i], false);
}

/* Lay the overlay out again and add to 'out' what it covered before and what it covers now.
 * Returns the new count; 'out' has room for 2 * NOTIFY_OVERLAY_RECTS more. */
static int overlay_areas(struct display_rect *out, int n)
{
    struct display_rect old[NOTIFY_OVERLAY_RECTS];
    int nold = nov;
    memcpy(old, ov, sizeof(old));
    nov = screen_covered() ? 0 : notify_layout(ov);      /* a full screen window has nothing over it */
    for (int i = 0; i < nov; i++) ov[i] = real_rect(ov[i]);
    size_t size = CURSOR_MAX * CURSOR_MAX + DND_PLATE_MAX_PIXELS * 9 / 4 + 64 * 64;    /* a plate at 150 % */
    if (full_id >= 0) {                                     /* the line and the signs are painted over too */
        struct display_rect h = real_rect(hint_rect());
        size += (size_t)rect_area(h) + (size_t)PX(SIGNS_ROOM_W) * PX(PANEL_H);
    }
    for (int i = 0; i < nov; i++) size += (size_t)rect_area(ov[i]);
    under_fit(size);
    for (int i = 0; i < nold; i++) out[n++] = old[i];
    for (int i = 0; i < nov; i++)
        if (i >= nold || memcmp(&ov[i], &old[i], sizeof(ov[i]))) out[n++] = ov[i];
    return n;
}

/* Add to 'out' (room for four) what a pointer move or a change of its picture changes, the drag's plate beside it
 * included, and remember what is shown */
static int pointer_areas(struct display_rect *out, int n)
{
    static struct display_rect plate_on;        /* where the plate was last composed */
    struct display_rect plate = { 0, 0, 0, 0 };
    if (dnd_plate_rect(mx, my, &plate)) plate = real_rect(plate);
    if (memcmp(&plate, &plate_on, sizeof(plate))) {
        if (plate_on.x1 > plate_on.x0) out[n++] = plate_on;
        if (plate.x1 > plate.x0) out[n++] = plate;
        plate_on = plate;
    }
    int shape = pointer_shape();
    uint32_t now = millis();
    if (cur_x == rmx && cur_y == rmy && !cursor_due(shape, now)) return n;
    if (hw_cursor) {
        if (!splash_screen_lock()) return n;                /* the screen is not ours any more */
        if (cursor_render(shape, now) && !cursor_upload(disp)) cursor_invalidate();
        cur_x = rmx; cur_y = rmy;
        disp->cursor_move(rmx, rmy);
        splash_screen_unlock();
        return n;
    }
    struct display_rect a = pointer_area();
    cursor_render(shape, now);
    cur_x = rmx; cur_y = rmy;
    struct display_rect b = pointer_area();
    if (a.x1 > a.x0 && a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1) out[n++] = rect_union(a, b);    /* one copy, no gap */
    else { out[n++] = a; out[n++] = b; }
    return n;
}

/* A display with a hardware cursor is given the arrow; false: the pointer is drawn in software */
static bool hw_cursor_init(void)
{
    cursor_render(WIN_CURSOR_DEFAULT, millis());
    return (disp->caps & DISPLAY_CAP_HW_CURSOR) && cursor_upload(disp);
}

static bool caps;

/* ---- trusted prompts ----
 * While one is shown everything else, the top bar and notifications included, lies under a dim. Today that is
 * the administrator dialog; the permission prompt joins by returning its window here once the sandbox marks
 * it as trusted. */
static struct win *trusted_prompt_window(void) { return NULL; }

bool gui_trusted_prompt_showing(void) { return admin_dialog_up() || confirm_dialog_up() || handoff_sheet_up() || trusted_prompt_window(); }

/* Over the composed desktop: the dim, then the prompt on it */
static void draw_trusted_prompt(struct gfx_surface *s)
{
    struct win *w = trusted_prompt_window();
    const int scale = s->scale;
    s->scale = 0;
    gfx_fill_real(s, 0, 0, screen_w, screen_h, UI_DS_PROMPT_DIM << 24);
    s->scale = scale;
    if (w) draw_window(s, w, true);
    handoff_sheet_draw(s);
    admin_draw(s);
    confirm_dialog_draw(s);
}

static void switcher_show(void);        /* in the keyboard section below */

/* The full screen window whose buffer the display can show as it is, with nothing over it (docs/graphics/gpu-compositor.md,
 * "Direct scanout"): its buffer is a whole screen of the display's format and pitch (pages in a row, as
 * present_buffer() needs), no line, sign, card, menu, plate, prompt or software pointer lies over it, and no
 * screenshot waits for the scene. NULL: compose. */
static struct win *direct_window(bool overlay)
{
    if (!disp->present_buffer || full_id < 0 || overlay || nov || hint_on || shot_wanted) return NULL;
    struct win *w = by_id(full_id);
    struct privsign signs[PRIV_KINDS];
    if (!w || w->stand || w->minimized || gpuwin_front(&w->gpu) || w->surf.w != screen_w || w->surf.h != screen_h ||
        w->surf.stride * 4 != disp->mode.pitch || full_signs(signs)) return NULL;
    if (pop.kind != P_NONE || clippop_up() || dnd_active() || winanim_active() || winswitch_panel() ||
        winswitch_wants_panel(now_ms()) || session_shield() || system_prompt()) return NULL;
    return hw_cursor || pointer_shape() == CURSOR_HIDDEN ? w : NULL;
}

/* The buffer the display reads, with a reference on its pages: a window may free them (resize, swap, close)
 * while the display still reads them */
static uint32_t *direct_px;

static size_t direct_bytes(void) { return (size_t)disp->mode.pitch * (size_t)screen_h; }

/* The display reads the scene's buffers again. A display that does not answer may still read the window's
 * pages: they are never freed then. */
static void direct_end(void)
{
    direct = false;
    if (direct_px && disp->release_buffer()) win_px_free(direct_px, direct_bytes());
    direct_px = NULL;
}

/* Show what changed of the full screen window straight from its buffer: nothing is composed or copied.
 * False: the display refused, compose instead. */
static bool direct_show(struct win *w)
{
    if (!splash_screen_lock()) return true;                 /* the screen is not ours any more */
    struct display_rect all = { 0, 0, screen_w, screen_h };
    bool same = w->surf.px == direct_px;
    bool ok = same || win_px_ref(w->surf.px, direct_bytes());
    /* After a swap the other buffer holds the frame whole, and what it changes is the damage, as for one buffer */
    if (ok) ok = disp->present_buffer(w->surf.px, direct ? dmg : &all, direct ? ndmg : 1);
    if (ok && !same) {                                      /* the display has left the old one */
        if (direct_px) win_px_free(direct_px, direct_bytes());
        direct_px = w->surf.px;
    } else if (!ok && !same) {
        win_px_free(w->surf.px, direct_bytes());
    }
    if (!ok) direct_end();
    splash_screen_unlock();
    if (ok) shown_via = VIA_SYNC;                           /* it returns once the pixels are on the screen */
    return ok;
}

/* Compose the damaged rectangles and show them. 'overlay': the notification overlay changed, show that in the
 * same frame. Returns the pixels redrawn. */
static uint32_t compose(bool overlay)
{
    if (!scene_shown) splash_finish();      /* the bar is full while the first frame is drawn */
    dark = setting_get_int("ui.dark", 0) != 0;
    accent = setting_accent_rgb();
    if (!theme_known) {                     /* the first frame: nobody has to be told */
        theme_known = true;
        theme_dark = dark;
        theme_accent = accent;
    }
    accent_idx = setting_get_int("ui.accent", 0);
    /* no menu of the dock and no menu of an app over a question of the system */
    if ((is_menu(pop.kind) || pop.kind == P_ABOUT || pop.kind == P_KEYS) && (gui_trusted_prompt_showing() || trusted_shown()))
        pop.kind = P_NONE;
    notify_set_inset(dk.edge == DOCK_RIGHT && dk.hide != DOCK_HIDE_ALWAYS ? dock_thickness(dk.small) : 0);
    dock_prepare();
    transition_gate();
    struct win *dw = direct_window(overlay);
    if (dw) {
        if (layered) { layered = false; layers_end(); }
        if (direct_show(dw)) {
            direct = true;
            uint32_t total = 0;
            for (int i = 0; i < ndmg; i++) total += (uint32_t)rect_area(dmg[i]);
            ndmg = 0;
            return total;
        }
    }
    if (direct) { direct_end(); damage(0, 0, GUI_W, GUI_H); }      /* the scene and the screen missed all of it */
    /* a layer per window, unless only the CPU may draw or a screenshot needs a whole scene */
    bool was_layered = layered;
    layered = composited && !shot_wanted && !session_shield() && !gui_trusted_prompt_showing() && !trusted_shown() &&
              !ending_overlaps(0, 0, GUI_W, GUI_H) && (apart || !winanim_active()) &&  /* the CPU draws those */
              !winswitch_panel() && !winswitch_wants_panel(now_ms());      /* the CPU draws the switcher */
    bool moved = false;
    if (layered) {
        bool whole = ndmg && rect_area(dmg[0]) >= screen_w * screen_h;
        layered = layers_prepare(whole, &moved);
    }
    if (!layered) layers_end();
    /* the scene, or what the composer holds, is not whole */
    if (layered != was_layered || moved) damage(0, 0, GUI_W, GUI_H);
    if (session_shield()) {                 /* login or lock screen: all of it, and nothing else */
        struct display_rect all = { 0, 0, screen_w, screen_h };
        session_draw(&scene, mx, my, caps);
        scene_smear(all);
        scene_shown = true;
        struct display_rect moved[2];
        pointer_areas(moved, 0);                /* take the new position: the whole screen is shown below */
        show(&all, 1);
        ndmg = 0;
        return (uint32_t)rect_area(all);
    }
    if (winswitch_wants_panel(now_ms())) switcher_show();
    bool switching = winswitch_panel();     /* its backdrop and panel are the whole screen */
    bool modal = gui_trusted_prompt_showing();
    if (modal) damage(0, 0, GUI_W, GUI_H);                  /* the dim lies over everything: all or nothing */
    uint32_t total = 0;
    bool bar = false;
    struct pop_geo pg;
    pop_hot = popup_probe(&pg);                             /* what this frame marks in an open popup */
    for (int i = 0; i < ndmg && full_id < 0 && !switching; i++)    /* the bar is laid out from live figures: all of it or nothing */
        if (dmg[i].y0 < PX(PANEL_H)) { damage(0, 0, GUI_W, PANEL_H); bar = true; break; }
    for (int i = 0; i < ndmg; i++) {
        if (switching) {
            scene_clip_base(dmg[i]);
            winswitch_draw(&scene, NULL, dark);
            gfx_clip_base(NULL, 0, 0, 0, 0);
        } else if (!layered) compose_rect(dmg[i], 0);       /* else show() composes what it cuts out */
        total += (uint32_t)rect_area(dmg[i]);
    }
    if (modal) { draw_trusted_prompt(&scene); scene_smear((struct display_rect){ 0, 0, screen_w, screen_h }); }
    scene_shown = true;
    uint64_t t0 = platform_time_us();
    struct display_rect out[MAX_DMG + 2 * NOTIFY_OVERLAY_RECTS + 4];
    int n = ndmg;
    memcpy(out, dmg, (size_t)ndmg * sizeof(dmg[0]));
    if (bar || overlay) n = overlay_areas(out, n);          /* bar: the bell's slot and the ages in the panel may have changed */
    n = pointer_areas(out, n);
    show(out, n);
    guiperf_part(GP_SHOW, (uint32_t)(platform_time_us() - t0));
    ndmg = 0;
    return total;
}

void win_set_menus(int id, const char *spec)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    uint32_t hash = 2166136261u, len = 0;
    for (const char *p = spec; *p; p++, len++) hash = (hash ^ (uint8_t)*p) * 16777619u;
    if (w && w->menu_set && w->menu_hash == hash && w->menu_len == len) w = NULL;      /* unchanged: nothing to do */
    if (w) {
        w->menu_set = true; w->menu_hash = hash; w->menu_len = len;
        bool had_paste = appmenu_paste_rows(&w->menu) != 0;
        appmenu_parse(&w->menu, spec);
        /* an open menu with a paste item, before or after, closes on any change: rows, titles and separators can
         * all move "Paste" under the pointer */
        if (pop.kind == P_WINMENU && pop.win_id == id && (had_paste || appmenu_paste_rows(&w->menu))) pop.kind = P_NONE;
        scene_dirty = true;
    }
    unlock_and_wake();
}


static struct win *win_at(int x, int y)
{
    for (int i = norder - 1; i >= 0; i--) {
        struct win *w = by_id(order[i]);
        if (w && !w->minimized && x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h + top_h(w))
            return is_bottom(w) && on_bar(y) ? NULL : w;     /* the desktop's rows under the bar take no pointer */
    }
    return NULL;
}

/* ---- resizing with the mouse ----
 * Only a window whose app handles WIN_EV_RESIZE (win_set_resizable), and never a maximized one, a question
 * over another window (win_set_over) or a trusted prompt. Nothing is drawn: the grab areas are invisible. */
static bool can_resize(const struct win *w) { return w->resizable && !w->maxed && !w->full && (!w->over || w->guest) && !w->trusted && !is_overlay(w); }

/* The window whose edge is at (x, y) and which edges of it, or NULL. Front to back: a window that covers the
 * point hides the grab areas of those behind it. */
static struct win *grip_at(int x, int y, int *edges)
{
    if (y < PANEL_H || pop.kind != P_NONE || clippop_up() || ending_overlaps(x, y, 1, 1) || on_dock(x, y)) return NULL;    /* above */
    for (int i = norder - 1; i >= 0; i--) {
        struct win *w = by_id(order[i]);
        if (!w || w->minimized) continue;
        int x1 = w->x + w->w, y1 = w->y + top_h(w) + w->h;
        if (can_resize(w) && x >= w->x - GRIP_OUT && x < x1 + GRIP_OUT && y >= w->y - GRIP_OUT && y < y1 + GRIP_OUT) {
            int e = (x < w->x + GRIP_IN ? EDGE_L : x >= x1 - GRIP_IN ? EDGE_R : 0) |
                    (y < w->y + GRIP_IN ? EDGE_T : y >= y1 - GRIP_IN ? EDGE_B : 0);
            if (e & (EDGE_L | EDGE_R)) e |= y < w->y + GRIP_CORNER ? EDGE_T : y >= y1 - GRIP_CORNER ? EDGE_B : 0;
            if (e & (EDGE_T | EDGE_B)) e |= x < w->x + GRIP_CORNER ? EDGE_L : x >= x1 - GRIP_CORNER ? EDGE_R : 0;
            if (e) { *edges = e; return w; }
        }
        if (x >= w->x && x < x1 && y >= w->y && y < y1) return NULL;
    }
    return NULL;
}

/* Give the window the size the drag asks for. Each size is a new pixel buffer, so the next one waits until
 * the app has taken the last (old_px is NULL again): a slow app is resized in fewer steps and no buffers
 * pile up. 'force': the drag has ended. The edge that does not move stays where it was. */
static void resize_apply(struct win *w, bool force)
{
    if ((rs.want_w != w->w || rs.want_h != w->h) && (force || (!w->old_px && !w->stand))) {
        damage_win(w);
        resize_client(w, rs.want_w, rs.want_h);
    }
    if (rs.edges & EDGE_L) w->x = rs.x + rs.w - w->w;
    if (rs.edges & EDGE_T) w->y = rs.y + rs.h - w->h;
}

/* The size the pointer asks for: at least the window's minimum, and no edge leaves the screen or goes under
 * the top bar. A window that already reaches past the screen is not shrunk for that. */
static int resize_limit(int v, int min, int max, int now)
{
    if (max < now) max = now;
    if (v > max) v = max;
    return v < min ? (min < now ? min : now) : v;
}

static void resize_move(struct win *w)
{
    int dx = mx - rs.mx, dy = my - rs.my;
    /* A pointer on the side of the screen takes the edge there: the few pixels between the edge and where
     * it was grabbed cannot be made up by moving further. */
    if ((mx <= 0 && rs.edges & EDGE_L) || (mx >= GUI_W - 1 && rs.edges & EDGE_R)) dx = mx <= 0 ? -GUI_W : GUI_W;
    if ((my <= PANEL_H && rs.edges & EDGE_T) || (my >= GUI_H - 1 && rs.edges & EDGE_B)) dy = my <= PANEL_H ? -GUI_H : GUI_H;
    rs.want_w = rs.w; rs.want_h = rs.h;
    if (rs.edges & (EDGE_L | EDGE_R))
        rs.want_w = resize_limit(rs.w + (rs.edges & EDGE_L ? -dx : dx), w->min_w,
                                 rs.edges & EDGE_L ? rs.x + rs.w - work_area(false).x0 : work_area(false).x1 - rs.x, rs.w);
    if (rs.edges & (EDGE_T | EDGE_B))
        rs.want_h = resize_limit(rs.h + (rs.edges & EDGE_T ? -dy : dy), w->min_h,
                                 rs.edges & EDGE_T ? rs.y + rs.h - PANEL_H : work_area(false).y1 - rs.y - top_h(w), rs.h);
    resize_apply(w, false);
}

static void resize_end(void)
{
    struct win *w = by_id(rs.id);
    if (w) {
        if (can_resize(w)) resize_apply(w, true);
        if (w->x != rs.x || w->y != rs.y) push_event(w, &(struct win_event){ .type = WIN_EV_MOVE, .x = w->x, .y = w->y });
    }
    rs.id = -1;
}

/* Do what a chosen row stands for. Returns false if the popup stays open (it changed its view). */
/* A prompt of the system is on the screen: no list of windows over it, and no window comes forward */
static bool trusted_shown(void)
{
    for_each_win(w) if (w->trusted && !w->minimized) return true;
    return false;
}

/* A row of the window list: restore, raise and focus that window */
static void choose_window(int id)
{
    struct win *w = by_id(id);
    if (w && !trusted_shown()) raise_app(w);
    pop.kind = P_NONE;
    scene_dirty = true;
}

/* Open a popup of this kind: no row chosen with the keys yet */
static void popup_open(int kind)
{
    pop.kind = kind;
    pop.sel = -1;
    pop.scroll = -1;
    scene_dirty = true;
}

static void open_bar_menu(int win_id, int idx)
{
    popup_open(P_WINMENU);
    pop.win_id = win_id;
    pop.idx = idx;
}

/* Ask every window of the app to close */
static void quit_app(const char *app)
{
    for (struct win *w = app_next(app, NULL); w; w = app_next(app, w)) request_close(w);
}

/* A click on an app of the dock, or Leader and its number: start it, raise it, minimise it, or list its windows */
static void dock_open(const char *id, bool was_listed)
{
    struct win *oldest;
    int n = app_windows(id, &oldest);
    if (!n) { win_launch(id); return; }
    if (trusted_shown()) return;
    if (n > 1) {
        if (was_listed) return;                                 /* a second click closes the list */
        strlcpy(pop.app, id, sizeof(pop.app));
        popup_open(P_WINLIST);
        return;
    }
    struct win *w = oldest, *f = by_id(focus_id);
    if (!w->minimized && f && base_of(f) == w) minimize_window(w);
    else raise_app(w);
}

/* A row of a popup. Returns false if the popup stays open (it changed its view). */
static bool popup_activate(int action, int win)
{
    if (action >= ACT_APP) {
        struct win *f = by_id(pop.win_id);
        if (f && !input_injected) fs_pressed(&f->press, millis());     /* a click on an item of its menu */
        for (int i = 0; f && !input_injected && i < f->menu.nitems; i++) {
            const struct appmenu_item *it = &f->menu.items[i];
            if (it->index == action - ACT_APP && it->paste && !it->disabled && !it->sep) paste_allow(f->id);
        }
        if (f) push_event(f, &(struct win_event){ .type = WIN_EV_MENU, .key = (uint32_t)(action - ACT_APP) });
    } else if (action >= ACT_START) {
        struct menu_app a;
        if (app_at(action - ACT_START, &a)) win_launch(a.cmd);
    } else if (action == ACT_MORE_APP) {
        dock_now(&dquery);
        int i = win;
        if (i < dquery.napps) {
            char id[DOCK_ID];
            strlcpy(id, dquery.app[i].id, sizeof(id));
            dock_open(id, false);
            return pop.kind == P_MORE;
        }
    } else {
        struct win *w = by_id(pop.win_id);
        switch (action) {
        case ACT_ALLAPPS:    pop.kind = P_APPS; return false;
        case ACT_PREFS:      win_launch("prefs"); break;
        case ACT_SHARE_PREFS: win_launch("prefs sharing"); break;
        case ACT_SHARE_STOP: share_stop_all(); break;
        case ACT_ABOUT:      win_launch("prefs about"); break;
        case ACT_LOCK:       if (session_lock) session_lock(); break;
        case ACT_LOGOUT:     if (session_logout && input_may(INPUT_ACT_LOGOUT)) ending_request(WIN_CLOSE_SIGN_OUT); break;
        case ACT_RESTART:    if (input_may(INPUT_ACT_RESTART)) ending_request(WIN_CLOSE_RESTART); break;
        case ACT_SHUTDOWN:   if (input_may(INPUT_ACT_SHUTDOWN)) ending_request(WIN_CLOSE_SHUTDOWN); break;
        case ACT_CLOSE_WIN:  if (w) request_close(w); break;
        case ACT_QUIT:       if (w) quit_app(app_of(w)); break;
        case ACT_MINIMISE:   if (w) minimize_window(w); break;
        case ACT_MAXIMISE:   if (w) toggle_maximize(w); break;
        case ACT_ABOUT_APP:  if (w) about_read(app_of(w)); popup_open(P_ABOUT); return false;
        case ACT_KEYS:       popup_open(P_KEYS); return false;
        case ACT_WINDOW:     choose_window(win); break;
        case ACT_NEW_WINDOW: win_launch(pop.app); break;
        case ACT_DOCK_QUIT:  quit_app(pop.app); break;
        case ACT_KEEP:
        case ACT_UNKEEP:
            dk.nkept = action == ACT_KEEP ? dock_ids_put(dk.kept, dk.nkept, DOCK_KEPT, pop.app, dk.nkept)
                                          : dock_ids_drop(dk.kept, dk.nkept, pop.app);
            dock_save();
            break;
        }
    }
    return true;
}

/* A click on a row, or Enter on it */
static void popup_row(const struct ditem *it)
{
    if (it->disabled || it->sep) return;        /* Enter can rest on a row that was dimmed after it was chosen */
    if (pop.kind == P_WINLIST) choose_window(it->win);
    else if (pop.kind == P_PRIVACY) { choose_privacy(it->win); pop.kind = P_NONE; }
    else if (popup_activate(it->action, it->win)) pop.kind = P_NONE;
    scene_dirty = true;
}

/* Up, Down and Enter in a menu, Left and Right between the menus of the bar. The keys start from the row under
 * the pointer, in a window list else from the active one. */
static void menu_key(uint32_t key)
{
    struct ditem d[POPUP_ROWS];
    struct pop_geo g;
    int px, py, n = build_popup(d, POPUP_ROWS, &px, &py);
    if (pop.kind == P_WINMENU && (key == WK_LEFT || key == WK_RIGHT)) {
        struct bar_layout b;
        bar_layout(&b);
        if (b.nmenus) open_bar_menu(pop.win_id, (pop.idx + (key == WK_LEFT ? b.nmenus - 1 : 1)) % b.nmenus);
        return;
    }
    if (!n) return;
    popup_geometry(d, n, px, py, &g);
    int at = pop.sel >= 0 ? pop.sel : popup_at(d, n, &g, mx, my);
    for (int i = 0; at < 0 && pop.kind == P_WINLIST && i < n; i++) if (d[i].mark == MARK_ACTIVE) at = i;
    if (at >= n) at = n - 1;
    if (key == WK_ENTER) { if (at >= 0) popup_row(&d[at]); return; }
    if (key != WK_UP && key != WK_DOWN) return;
    /* at the end of the part of a long list that is shown, the list moves and the choice stays */
    if (at >= 0 && (d[at].action == ACT_WINDOW || d[at].action == ACT_MORE_APP)) {
        int next = key == WK_UP ? at - 1 : at + 1;
        bool edge = next < 0 || next >= n || d[next].info;
        /* the whole scene: the new rows may make the list wider */
        if (edge && key == WK_UP && pop.scroll > 0) { pop.scroll--; pop.sel = at; scene_dirty = true; return; }
        if (edge && key == WK_DOWN && pop.scroll < pop.scroll_max) { pop.scroll++; pop.sel = at; scene_dirty = true; return; }
    }
    for (int k = 0; k < n; k++) {
        at = key == WK_UP ? (at <= 0 ? n - 1 : at - 1) : (at + 1) % n;
        if (!d[at].sep && !d[at].disabled && !d[at].info) break;
    }
    pop.sel = at;
    damage(g.x, g.y, g.w, g.h);
}

/* F10: the first menu of the bar, its first row chosen; again: closed. false: the key is the app's */
static bool menus_key(void)
{
    struct bar_layout b;
    bar_layout(&b);
    if (b.win && !strcmp(app_of(b.win), "terminal") && pop.kind == P_NONE) return false;   /* programs in it use F10 */
    if (pop.kind == P_WINMENU) { pop.kind = P_NONE; scene_dirty = true; return true; }
    if (b.win && b.nmenus) {
        open_bar_menu(b.win->id, 0);
        menu_key(WK_DOWN);
    }
    return true;
}

/* Leader+n: the n-th app of the dock */
static void dock_key(int n)
{
    dock_now(&dquery);
    if (n >= dquery.napps) return;
    char id[DOCK_ID];
    strlcpy(id, dquery.app[n].id, sizeof(id));
    bool listed = pop.kind == P_WINLIST && !strcmp(pop.app, id);
    pop.kind = P_NONE;
    scene_dirty = true;
    dock_open(id, listed);
}

/* A key while a popup is open: Esc closes it; the start menu takes text for its search field, and Enter
 * starts the first app that is left; the other menus are walked with the arrows. */
static void popup_key(int code)
{
    uint32_t key, ch;
    if (code == 1) { pop.kind = P_NONE; scene_dirty = true; return; }
    if (is_menu(pop.kind)) {
        if (keymap_translate(code, mods, &key, &ch)) menu_key(key);
        return;
    }
    if (pop.kind == P_WIFI) {                                   /* a password, under a network */
        if (keymap_translate(code, mods, &key, &ch) && !(mods & (WIN_MOD_CTRL | WIN_MOD_ALT)) && wifi_popup_key(key, ch))
            scene_dirty = true;
        return;
    }
    if (pop.kind != P_START && pop.kind != P_APPS) return;
    if (!keymap_translate(code, mods, &key, &ch)) return;
    struct pop_geo before, after;
    popup_probe(&before);
    if (key == WK_BACKSPACE) {
        if (!start_qn) return;
        start_q[--start_qn] = 0;
    } else if (key == WK_ENTER) {
        struct menu_app a;
        for (int i = 0; start_qn && app_at(i, &a); i++)
            if (start_shown(i, &a, true)) { win_launch(a.cmd); pop.kind = P_NONE; scene_dirty = true; break; }
        return;
    } else if (ch >= 32 && ch < 127 && !(mods & (WIN_MOD_CTRL | WIN_MOD_ALT)) && start_qn < (int)sizeof(start_q) - 1) {
        start_q[start_qn++] = (char)(ch >= 'A' && ch <= 'Z' ? ch | 0x20 : ch);
        start_q[start_qn] = 0;
    } else return;
    pop_hot = popup_probe(&after);                              /* the list got shorter or longer */
    damage(before.x, before.y, before.w, before.h);
    damage(after.x, after.y, after.w, after.h);
}

static bool sound_drag;                 /* the button went down on the slider of the sound popup */

/* A click on the sound popup */
static void sound_press(const struct pop_geo *g, int hit)
{
    if (hit == SOUND_HIT_SETTINGS) {
        win_launch("prefs sound");
        pop.kind = P_NONE;
    } else if (hit == SOUND_HIT_SONG) {                         /* the app that plays comes to the front */
        int pid;
        uint32_t serial;
        for (struct win *w = media_owner(&pid, &serial) ? wins_first : NULL; w; w = w->next)
            if (w->used && w->owner == pid && w->owner_serial == serial && !trusted_shown()) {
                raise_app(w);
                pop.kind = P_NONE;
                break;
            }
    } else {
        sound_drag = hit == SOUND_HIT_SLIDER;
        sound_popup_press(hit, g->x, mx);
    }
}

/* A press while a popup is open, or on the bar. Returns true if consumed. */
static bool bar_press(int button)
{
    if (pop.kind != P_NONE) {
        struct ditem d[POPUP_ROWS];
        struct pop_geo g;
        int px, py;
        int n = build_popup(d, POPUP_ROWS, &px, &py);
        popup_geometry(d, n, px, py, &g);
        if ((n || pop.kind == P_APPS || pop.kind == P_QUICK || pop.kind == P_SOUND || pop.kind == P_WIFI || pop.kind == P_BT || pop.kind == P_BATTERY) && mx >= g.x && mx < g.x + g.w && my >= g.y && my < g.y + g.h) {
            int i = popup_at(d, n, &g, mx, my);
            if (button != 1) return true;
            if (pop.kind == P_SOUND) {
                if (i >= 0) sound_press(&g, i);
            } else if (pop.kind == P_BATTERY) {          /* nothing in it to press */
            } else if (pop.kind == P_WIFI) {
                if (i == WIFI_HIT_SETTINGS || i == WIFI_HIT_OTHER) { win_launch("prefs wi-fi"); pop.kind = P_NONE; }
                else if (i >= 0) wifi_popup_press(i);
            } else if (pop.kind == P_BT) {
                if (i == BT_HIT_SETTINGS) { win_launch("prefs bluetooth"); pop.kind = P_NONE; }
                else if (i >= 0) bt_popup_press(i);
            } else if (pop.kind == P_QUICK) {
                if (i >= 0 && quick_activate(i)) pop.kind = P_NONE;
            } else if (pop.kind == P_APPS) {
                if (i == HOT_BACK) pop.kind = P_START;
                else if (i >= 0) { popup_activate(ACT_START + i, 0); pop.kind = P_NONE; }
            } else if (i >= 0) popup_row(&d[i]);
            scene_dirty = true;
            return true;
        }
    }
    int was = pop.kind, was_i = pop.idx;
    pop.kind = P_NONE;
    pop.sel = -1;
    scene_dirty = true;
    if (on_bar(my) && button == 1) {
        struct bar_layout b;
        bar_layout(&b);
        if (mx >= b.logo_x && mx < b.logo_x + CELL) {
            if (was != P_START && was != P_APPS) { popup_open(P_START); start_qn = 0; start_q[0] = 0; }
            return true;
        }
        if (b.rec_w && mx >= b.rec_x && mx < b.rec_x + b.rec_w) {      /* "Stop recording": the app is told */
            struct win *rec = by_id(b.rec_id);
            if (rec) push_event(rec, &(struct win_event){ .type = WIN_EV_CLOSE, .key = WIN_CLOSE_WINDOW });
            return true;
        }
        for (int i = 0; i < b.nsigns; i++)             /* before the menus, which they may lie on */
            if (mx >= b.sign[i].x && mx < b.sign[i].x + b.sign[i].w) {
                if (!(was == P_PRIVACY && was_i == b.sign[i].x) && !trusted_shown()) {
                    popup_open(P_PRIVACY);
                    pop.idx = b.sign[i].x;
                }
                return true;
            }
        if (b.share_x >= 0 && mx >= b.share_x && mx < b.share_x + CELL) {
            if (was != P_SHARE && !trusted_shown()) { pop.kind = P_SHARE; pop.idx = b.share_x; }
            return true;
        }
        if (mx >= b.pwr_x && mx < b.pwr_x + CELL) { if (was != P_QUICK && was != P_POWER) quick_open(); return true; }
        if (b.bat_w && mx >= b.bat_x && mx < b.bat_x + b.bat_w) { if (was != P_BATTERY) popup_open(P_BATTERY); return true; }
        if (b.snd_x >= 0 && mx >= b.snd_x && mx < b.snd_x + CELL) { if (was != P_SOUND) popup_open(P_SOUND); return true; }
        if (b.wifi_x >= 0 && mx >= b.wifi_x && mx < b.wifi_x + CELL) {
            if (was != P_WIFI) { wifi_popup_open(); popup_open(P_WIFI); }
            return true;
        }
        if (b.bt_x >= 0 && mx >= b.bt_x && mx < b.bt_x + CELL) { if (was != P_BT) popup_open(P_BT); return true; }
        int m = bar_menu_at(&b, mx);
        if (m >= 0 && !(was == P_WINMENU && was_i == m) && !trusted_shown() && !blocked(b.win)) open_bar_menu(b.win->id, m);
        return true;
    }
    return was != P_NONE;          /* a click that only closed a popup does not reach the windows */
}

/* ---- the pointer on the dock ---- */
/* A button went down: true when it was on the dock, which keeps it */
static bool dock_press(int button, bool was_listed)
{
    if (!on_dock(mx, my)) return false;
    dock_now(&dquery);
    int i = dock_at(&dquery.plan, mx, my);
    if (i < 0) return true;
    const struct dock_cell *c = &dquery.plan.cell[i];
    const char *id = c->kind == DOCK_APP ? dquery.app[c->app].id : "";
    if (button == 1) {
        dpress.down = true;
        dpress.drag = false;
        dpress.kind = c->kind;
        dpress.x = mx; dpress.y = my;
        strlcpy(dpress.app, id, sizeof(dpress.app));
        if (was_listed && c->kind == DOCK_APP) dpress.kind = -1;    /* this press only closed the app's list */
    } else if (button == 2 && c->kind == DOCK_APP && !trusted_shown()) {
        strlcpy(pop.app, id, sizeof(pop.app));
        popup_open(P_DOCKMENU);
    }
    scene_dirty = true;
    return true;
}

/* The button that went down on the dock came up: a click, or the end of a drag */
static void dock_release(void)
{
    bool drag = dpress.drag;
    dpress.down = false;
    scene_dirty = true;
    if (!dock_shown() && !drag) return;
    dock_now(&dquery);
    int i = dock_at(&dquery.plan, mx, my);
    if (i < 0) return;                                          /* let go elsewhere: nothing */
    const struct dock_cell *c = &dquery.plan.cell[i];
    if (drag) {
        int at = dock_drop_at(&dquery.plan, dquery.nkept, mx, my);
        bool kept = dock_ids_find(dk.kept, dk.nkept, dpress.app) >= 0;
        /* an app that is not kept is kept only when it is let go among the kept ones */
        if (!kept && !(c->kind == DOCK_APP && c->app < dquery.nkept)) return;
        int before = at < dquery.nkept ? dock_ids_find(dk.kept, dk.nkept, dquery.app[at].id) : dk.nkept;
        dk.nkept = dock_ids_put(dk.kept, dk.nkept, DOCK_KEPT, dpress.app, before < 0 ? dk.nkept : before);
        dock_save();
        return;
    }
    if (c->kind != dpress.kind) return;
    if (c->kind == DOCK_TRASH) win_launch("explorer trash:");
    else if (c->kind == DOCK_MORE) popup_open(P_MORE);
    else if (!strcmp(dquery.app[c->app].id, dpress.app)) dock_open(dpress.app, false);
}

/* ---- the clipboard history popup (clippopup.c; docs/ui/text-input.md, "Clipboard history") ----
 * It is open only while the desktop takes input: the login and lock screens, the administrator dialog, a
 * trusted prompt and the shutdown panel close it and keep it from opening. Injected input neither opens nor
 * operates it. */
static bool clip_popup_barred(void)
{
    return session_shield() || gui_trusted_prompt_showing() || trusted_shown() || ending_overlaps(0, 0, GUI_W, GUI_H);
}

static void clip_popup_open(void)
{
    if (input_injected || clippop_up() || clip_popup_barred()) return;
    gui_modal_opened();                             /* other popups, drags and held keys end */
    rs.id = -1;
    im_reset();
    clippop_open(GUI_W, GUI_H, focus_id);
}

/* The window gets the keyboard back and is told to paste: straight into its queue, past the keymap and the
 * input method. It may read the clipboard once for this pick. */
static void paste_into(int id)
{
    struct win *w = by_id(id);
    if (!w || w->minimized || !may_raise(w)) return;
    if (focus_id != id) raise(id);
    if (focus_id != id || blocked(w)) return;
    if (!input_injected) paste_allow(id);
    push_event(w, &(struct win_event){ .type = WIN_EV_KEY, .key = WK_PASTE, .down = 1 });
}

static void clip_popup_done(enum clippop_result r)
{
    if (r == CLIPPOP_SAME) return;
    scene_dirty = true;
    if (r == CLIPPOP_PASTE) paste_into(clippop_target());
}

/* ---- hand-off to the login and lock screen ----
 * The one place where input goes to gui/session.c instead of the desktop. Every input event enters through
 * handle() below; pointer_button(), pointer_move(), key_event() and the wheel ask here first, and when the
 * shield is up (session_state() != SESSION_ACTIVE) nothing else sees the event. A check that must run before
 * the hand-off (for example on injected input) belongs at the top of handle(). */
enum { IN_KEY, IN_BUTTON, IN_MOVE, IN_SCROLL };

static bool shield_input(int what, uint32_t key, uint32_t ch, bool down)
{
    if (confirm_dialog_up() && !session_shield()) return true;     /* answered past the desktop, or not at all */
    if (handoff_sheet_up() && !admin_dialog_up() && !session_shield()) {
        if (what == IN_KEY) { if (down) handoff_sheet_key(key); }
        else if (what == IN_BUTTON) { if (down && key == 1) handoff_sheet_click(mx, my); }
        return true;
    }
    if (admin_dialog_up() && !session_shield()) {           /* the administrator dialog takes it all */
        if (what == IN_KEY) { if (down) admin_key(key, ch, mods); }
        else if (what == IN_BUTTON) { if (down && key == 1) admin_click(mx, my); }
        return true;
    }
    if (!session_shield()) return false;
    if (what == IN_KEY) { if (down) session_key(key, ch, mods); }
    else if (what == IN_BUTTON) { if (key == 1) { if (down) session_click(mx, my); else session_release(mx, my); } }
    else if (what == IN_MOVE) { if (session_hover(mx, my)) scene_dirty = true; }
    else if (what == IN_SCROLL) { if (session_wheel((int)(int32_t)key)) scene_dirty = true; }
    return true;
}

/* ---- what drag and drop asks of the server (gui/dnd.h) ---- */
static void dnd_fill(const struct win *w, struct dnd_window *out)
{
    *out = (struct dnd_window){ .id = w->id, .x = client_x(w), .y = client_y(w), .owner = w->owner,
                                .owner_serial = w->owner_serial, .uid = w->uid, .trusted = stays_above(w) };
    irq_state_t f = arch_irq_save();                /* the process is not released while it is looked at */
    const struct proc *p = task_alive(w->owner, w->owner_serial) ? tasks[w->owner].proc : NULL;
    out->sandboxed = p && (!p->is_system || p->restrict_level);
    out->restricted = p && (p->restrict_level || p->deny || p->helper);
    arch_irq_restore(f);
}

bool dnd_host_window_at(int x, int y, struct dnd_window *out)
{
    if (session_shield() || pop.kind != P_NONE || clippop_up() || on_bar(y) || note_at(x, y) || sign_at(x, y) >= 0 ||
        ending_overlaps(x, y, 1, 1) || on_dock(x, y))
        return false;
    const struct win *w = win_at(x, y);
    if (!w || y < w->y + top_h(w) || blocked(w)) return false;
    dnd_fill(w, out);
    return true;
}

bool dnd_host_window(int id, struct dnd_window *out)
{
    const struct win *w = by_id(id);
    if (w) dnd_fill(w, out);
    return w != NULL;
}

void dnd_host_pointer(int *x, int *y, unsigned *m) { *x = mx; *y = my; *m = mods; }

bool dnd_host_blocked(void) { return session_shield() || gui_trusted_prompt_showing() || trusted_shown(); }

bool dnd_host_press_held(int id, unsigned *button, bool *injected)
{
    if (session_shield() || gui_trusted_prompt_showing() || trusted_shown() || grab_id != id || !(mbuttons & 3) ||
        drag_id >= 0 || rs.id >= 0 || dpress.down)
        return false;
    *button = grab_left && (mbuttons & 1) ? 1u : mbuttons & 2 ? 2u : 1u;
    *injected = grab_injected;
    return true;
}

void dnd_host_press_end(int id)
{
    struct win *w = by_id(id);
    if (w) push_event(w, &(struct win_event){ .type = WIN_EV_MOUSE_UP, .button = (uint8_t)(grab_left ? 1 : 2),
                                              .mods = (uint8_t)mods, .x = client_x(w), .y = client_y(w) });
    grab_id = -1;
    grab_left = false;
    pop.kind = P_NONE;
    clippop_close();
    scene_dirty = true;
}

void dnd_host_refused(void) { cursor_refuse(millis()); }

void dnd_host_raise(int id)
{
    struct win *w = by_id(id);
    if (w && !is_bottom(w)) raise_app(w);      /* the desktop stays where it is, and the keyboard with it */
}

void dnd_host_post(int id, const struct win_event *ev)
{
    struct win *w = by_id(id);
    if (w) push_event(w, ev);
}

void dnd_host_damage(struct display_rect r) { damage(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0); }

/* ---- the pointer leaving a window ----
 * A window that was told the pointer is over its client area (struct win, pointed) gets one
 * WIN_EV_MOUSE_LEAVE when it no longer is, whatever the reason: the display server loop compares every turn,
 * so a window that opens, closes, moves or is raised under a still pointer needs no call of its own. */

/* The window whose client area the pointer is over, or NULL */
static struct win *pointed_window(void)
{
    if (session_shield() || pop.kind != P_NONE || clippop_up() || on_bar(my) || note_at(mx, my) || sign_at(mx, my) >= 0 ||
        ending_overlaps(mx, my, 1, 1) || on_dock(mx, my)) return NULL;
    struct win *w = win_at(mx, my);
    return w && in_client(w, mx, my) && !blocked(w) ? w : NULL;
}

/* Tell every window but 'inside' that the pointer has left it. A queue with only the room kept for keys and
 * buttons left is not used: the event stays owed. */
static void leave_others(const struct win *inside)
{
    for_each_win(w) {
        if (!w->pointed || w == inside || evq_count(&w->evq) >= EVQ_SIZE - EVQ_RESERVE) continue;
        w->pointed = false;
        push_event(w, &(struct win_event){ .type = WIN_EV_MOUSE_LEAVE });
    }
}

/* WIN_EV_THEME. compose() reads dark and accent for drawing; here they are compared with what the windows were
 * told, so nothing is read for this. A window is not told while the screen is locked (WIN_EV_SESSION is the only
 * event then), nor when only the queue room kept for keys and buttons is left: it stays owed. */
static void theme_flush(void)
{
    if (!theme_known) return;
    if (dark != theme_dark || accent != theme_accent) {
        theme_dark = dark;
        theme_accent = accent;
        for_each_win(w) w->theme_owed = true;
    }
    if (session_shield()) return;
    for_each_win(w) {
        if (!w->theme_owed) continue;
        /* one that waits is brought up to date in place and takes no room */
        if (evq_count(&w->evq) >= EVQ_SIZE - EVQ_RESERVE && !evq_waiting(&w->evq, WIN_EV_THEME)) continue;
        w->theme_owed = false;
        push_event(w, &(struct win_event){ .type = WIN_EV_THEME, .down = theme_dark, .key = theme_accent & 0xFFFFFFu });
    }
}

/* Is window w part of the list of user `uid`? The windows the top bar has chips for, and never a trusted one.
 * There is no per-window "no capture" mark yet; one would be tested here (see the privacy shield). */
static bool listed(const struct win *w, int uid) { return w && w->used && !w->trusted && w->uid == uid && has_chip(w); }

/* May user `uid` be told about windows now? Only the signed-in user, in front of an unlocked screen. */
static bool may_list(int uid) { return uid == session_uid() && !session_shield() && !gui_trusted_prompt_showing(); }

/* What counts as a change of the answer: which windows there are, whose they are, and each one's focus, state
 * and place; not the order alone, which changes with the focus. An empty answer is 0. */
static uint32_t views_hash(int uid)
{
    uint32_t sum = 0;
    if (!may_list(uid)) return 0;
    for_each_win(w) {
        if (!listed(w, uid)) continue;
        const uint32_t f[] = { (uint32_t)w->id, (uint32_t)w->owner, w->owner_serial, (uint32_t)(w->id == focus_id),
                               w->minimized, (uint32_t)w->x, (uint32_t)w->y, (uint32_t)w->w, (uint32_t)w->h };
        uint32_t h = 2166136261u;
        for (unsigned k = 0; k < sizeof(f) / sizeof(f[0]); k++) h = (h ^ f[k]) * 16777619u;
        sum += h;                   /* a sum: independent of the order */
    }
    return sum;
}

/* The answer and, when asked for, the watch: one hold of the lock, so that no change falls between them. */
int win_views(int uid, struct win_view *out, int max, const struct win_watch *watch)
{
    if (!ready) return 0;
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    rmutex_lock(&lock);
    int n = 0;
    for (int i = 0; may_list(uid) && i < norder && (n < max || !out); i++) {
        const struct win *w = by_id(order[i]);
        if (!listed(w, uid)) continue;
        if (!out) { n++; continue; }
        struct win_view *v = &out[n++];
        memset(v, 0, sizeof(*v));
        *v = (struct win_view){ .id = w->id, .x = w->x, .y = w->y, .w = w->w, .h = w->h,
                                .active = w->id == focus_id, .minimized = w->minimized };
        strlcpy(v->app, app_of(w), sizeof(v->app));
    }
    uint32_t answered = watch ? views_hash(uid) : 0;
    for (struct win *w = watch ? wins_first : NULL; w; w = w->next) {
        if (!w->used || w->owner != me->id || w->owner_serial != me->serial || w->uid != uid) continue;
        w->watches = true;
        w->list_owed = false;
        w->watch_ref = watch->ref;
        w->list_hash = answered;
        strlcpy(w->watch_app, watch->app, sizeof(w->watch_app));
    }
    unlock_and_wake();
    return n;
}

bool win_view_app(int uid, int id, char *app, size_t cap)
{
    bool found = false;
    rmutex_lock(&lock);
    const struct win *w = ready ? by_id(id) : NULL;
    if (w && may_list(uid) && listed(w, uid)) {
        strlcpy(app, app_of(w), cap);
        found = true;
    }
    rmutex_unlock(&lock);
    return found;
}

/* ---- thumbnails (win_thumbnail) ---- */
#define THUMB_MIN_REDUCE 4          /* at least this much smaller than the window, so that text cannot be read */
#define THUMB_EVERY_MS 1000         /* one new picture of a window in this time */

/* Is the content of w not to be shown: itself, the window it is a question of, or a question over it */
static bool kept_private(const struct win *w)
{
    for_each_win(o) {
        if (o != w && o->id != w->over && o->over != w->id) continue;
        if (o->no_capture || (o->lifting && (o->presents == o->lifted_at || o->flip_due || gpuwin_waits(&o->gpu))) || o->trusted || !strcmp(app_of(o), "keyapp")) return true;
    }
    return false;
}

#ifdef C3_TESTS
bool win_test_excluded(int id)
{
    rmutex_lock(&lock);
    const struct win *w = by_id(id);
    bool r = w && kept_private(w);
    rmutex_unlock(&lock);
    return r;
}
#endif

/* The window that may be pictured for `uid`, or NULL. Every answer is checked with this, a cached one too. */
static struct win *picturable(int uid, int id)
{
    struct win *w = by_id(id);
    if (!may_list(uid) || trusted_shown() || !listed(w, uid)) return NULL;   /* a question of the system is up */
    if (!kept_private(w)) return w;
    thumb_drop(w);
    return NULL;
}

/* Each pixel of out[ow * oh] is the average of a k by k block of the source */
static void shrink(const uint32_t *src, int stride, int k, uint32_t *out, int ow, int oh, int sw, int sh)
{
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++) {
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int j = y * k; j < (y + 1) * k && j < sh; j++)
                for (int i = x * k; i < (x + 1) * k && i < sw; i++, n++) {
                    uint32_t p = src[j * stride + i];
                    r += p >> 16 & 255; g += p >> 8 & 255; b += p & 255;
                }
            out[y * ow + x] = n ? (r / n) << 16 | (g / n) << 8 | b / n : 0;
        }
}

/* One picture is made at a time (the mutex), from a copy taken under the display server's lock and scaled
 * outside it; the copy is freed at once, it holds another program's pixels. At most one copy a frame. */
int win_picture(int uid, int id, uint32_t *pixels, int *w_out, int *h_out)
{
    static struct rmutex one = RMUTEX_INIT;     /* taken before `lock`, never inside it */
    static uint32_t last_copy;
    uint32_t *copy = NULL;
    if (!ready) return WIN_THUMB_REFUSED;
    rmutex_lock(&one);
    rmutex_lock(&lock);
    int result = WIN_THUMB_REFUSED, cw = 0, ch = 0, scale = 100;
    uint32_t seen = 0, now = now_ms(), serial = 0;
    int owner = 0;
    struct win *w = picturable(uid, id);
    if (w && w->thumb && (now - w->thumb_at < THUMB_EVERY_MS || w->presents == w->thumb_presents)) {
        memcpy(pixels, w->thumb, (size_t)w->thumb_w * w->thumb_h * 4);
        *w_out = w->thumb_w;
        *h_out = w->thumb_h;
        result = 0;
    } else if (w && ((w->stand && w->marked_once) || now - last_copy < FRAME_US / 1000)) {
        /* a held picture may be from while the window was private: wait for the app's own frame */
        result = WIN_THUMB_LATER;
    } else if (w) {
        /* while a resize waits for the app, what the screen shows is the held picture */
        const struct gfx_surface *shown = w->stand ? &w->stand_surf : &w->surf;
        const uint32_t *src = shown->px;
        gpu_pull_all(w);
        cw = shown->w;
        ch = shown->h;
        scale = shown->scale ? shown->scale : 100;
        const int strip = scale == 100 ? TITLE_H : gfx_px(TITLE_H, scale);
        if (tabbed(w) && ch > strip) { src += (size_t)cw * strip; ch -= strip; }   /* without the strip */
        size_t need = (size_t)cw * ch * 4;
        copy = screen_alloc(need);             /* a maximized window is nearly as large as the screen */
        if (copy) {
            memcpy(copy, src, need);
            /* a swap still to come: this is the frame before it, so the picture is made again */
            seen = w->presents - (w->flip_due || gpuwin_waits(&w->gpu) ? 1 : 0);
            owner = w->owner;
            serial = w->owner_serial;
            last_copy = now;
            result = 1;                                 /* to be scaled */
        } else result = WIN_THUMB_LATER;
    }
    rmutex_unlock(&lock);
    if (result == 1) {
        int longer = cw > ch ? cw : ch;
        int k = (longer + WIN_THUMB_SIDE - 1) / WIN_THUMB_SIDE;
        const int least = (THUMB_MIN_REDUCE * scale + 99) / 100;     /* against the logical size: text stays unreadable */
        if (k < least) k = least;
        int ow = cw / k ? cw / k : 1, oh = ch / k ? ch / k : 1;
        shrink(copy, cw, k, pixels, ow, oh, cw, ch);
        crypto_wipe(copy, (size_t)cw * ch * 4);
        screen_free(copy, (size_t)cw * ch * 4);
        rmutex_lock(&lock);
        w = picturable(uid, id);                        /* what held before the scaling may not hold now */
        if (w && (w->owner != owner || w->owner_serial != serial)) w = NULL;
        result = w ? 0 : WIN_THUMB_REFUSED;
        if (w) {
            thumb_drop(w);
            /* pages, not the heap: every window may have one, and it must not end with the task that asked */
            w->thumb = page_spare() ? win_px_alloc((size_t)ow * oh * 4) : NULL;
            if (w->thumb) {
                memcpy(w->thumb, pixels, (size_t)ow * oh * 4);
                w->thumb_w = ow; w->thumb_h = oh; w->thumb_at = now; w->thumb_presents = seen;
            }
            *w_out = ow;
            *h_out = oh;
        }
        rmutex_unlock(&lock);
    }
    rmutex_unlock(&one);
    return result;
}

int win_set_cursor(int id, int shape)
{
    if (shape < 0 || shape >= WIN_CURSOR_COUNT) return -1;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) w->cursor = (uint8_t)shape;      /* the server's loop sees the change (cursor_stale) */
    unlock_and_wake();
    return w ? 0 : -1;
}

int win_set_recording(int id, bool on)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) {
        w->recording = on;
        if (on) { w->recording_since = now_ms(); w->minimized = true; }  /* nothing of it is shown */
        scene_dirty = true;
    }
    unlock_and_wake();
    return w ? 0 : -1;
}

int win_set_no_capture(int id, bool on)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) {
        if (on) {
            w->no_capture = w->marked_once = w->back_secret = true;
            w->lifting = false;
            thumb_drop(w);
        } else if (w->no_capture) {
            w->lifted_at = w->presents;
            w->lifting = true;
            w->no_capture = false;
        }
    }
    unlock_and_wake();
    return w ? 0 : -1;
}

/* A new window of a program that watches the list is told as its other windows are */
static void watch_inherit(struct win *win)
{
    for_each_win(o) {
        if (o == win || !o->watches || o->owner != win->owner || o->owner_serial != win->owner_serial) continue;
        win->watches = true;
        win->watch_ref = o->watch_ref;
        win->list_hash = o->list_hash;
        strlcpy(win->watch_app, o->watch_app, sizeof(win->watch_app));
        return;
    }
}

/* WIN_EV_WINDOWS, with the same limits as theme_flush(). `changed`: something on the screen changed since the
 * last frame; only then can the answer differ, so an idle desktop computes nothing. Nothing is compared while a
 * window is being dragged, so that a drag is told once, at its end. */
static void windows_flush(bool changed)
{
    static bool stale;
    stale |= changed;
    if (drag_id >= 0 || rs.id >= 0 || session_shield() || gui_trusted_prompt_showing()) return;
    uint32_t now = 0;
    bool hashed = false;                        /* once for all watchers: they are the signed-in user's */
    for_each_win(w) {
        if (!w->watches || w->uid != session_uid()) continue;
        if (stale) {
            if (!hashed) { now = views_hash(w->uid); hashed = true; }
            if (now != w->list_hash) { w->list_hash = now; w->list_owed = true; }
        }
        if (!w->list_owed || evq_count(&w->evq) >= EVQ_SIZE - EVQ_RESERVE) continue;
        w->list_owed = false;
        if (perm_windows_allowed(w->watch_ref, w->watch_app, w->uid))
            push_event(w, &(struct win_event){ .type = WIN_EV_WINDOWS });
    }
    stale = false;
}

static void leave_check(void)
{
    if ((mbuttons & 3 && (grab_id >= 0 || drag_id >= 0)) || mid_id >= 0 || rs.id >= 0) return;  /* at the release */
    if (!session_shield()) leave_others(pointed_window());          /* a locked window gets no events */
}

/* 'w' is about to be told where the pointer is */
static void pointer_told(struct win *w)
{
    leave_others(w);
    w->pointed = true;
}

static bool close_overlays(void);       /* quick search, in the keyboard section below */
static bool full_leader;                /* Leader went down in full screen, which has not ended yet (handle) */
/* The user closes a window. The first request only asks the app. A second one, when the app has not even read
 * the first for 2 seconds, is a force close: the whole process or app that owns the window is ended, with all
 * its windows, not only the window taken off the screen. */
static void drag_begin(const struct win *w)
{
    drag_id = w->id; drag_dx = mx - w->x; drag_dy = my - w->y;
    drag_x0 = w->x; drag_y0 = w->y;
    drag_moves = false;
}

static void resize_begin(const struct win *w, int edges, int button)
{
    rs.id = w->id; rs.edges = edges; rs.button = button; rs.mx = mx; rs.my = my;
    drag_moves = false;
    rs.x = w->x; rs.y = w->y; rs.w = rs.want_w = w->w; rs.h = rs.want_h = w->h;
}

/* Leader held over a window: the left button moves it from any point of it, the right one resizes it by the
 * corner nearest the pointer. The app sees nothing of the press, also when the window cannot be moved. False
 * on the desktop, where the press goes its usual way. */
static bool leader_press(int button)
{
    struct win *w = win_at(mx, my);
    if (!w || is_bottom(w)) return false;
    if (w->id != focus_id || order[norder - 1] != w->id) raise(w->id);
    if (button == 1 && !w->maxed) drag_begin(w);
    else if (button == 2 && can_resize(w))
        resize_begin(w, (mx < w->x + w->w / 2 ? EDGE_L : EDGE_R) | (my < w->y + (top_h(w) + w->h) / 2 ? EDGE_T : EDGE_B),
                     button);
    return true;
}

/* The wheel over an open menu that holds a longer window list than it shows: move the list */
static bool popup_scroll(int lines)
{
    if (!is_menu(pop.kind)) return false;
    struct pop_geo g;
    popup_probe(&g);
    if (!pop.scroll_max || mx < g.x || mx >= g.x + g.w || my < g.y || my >= g.y + g.h) return false;
    pop.scroll -= lines;
    pop.scroll = pop.scroll < 0 ? 0 : pop.scroll > pop.scroll_max ? pop.scroll_max : pop.scroll;
    pop.sel = -1;
    scene_dirty = true;
    return true;
}

/* Is the pointer on the speaker cell, or on the volume row of its popup? */
static bool on_speaker(void)
{
    if (!sound_gui_present() || screen_covered()) return false;
    struct bar_layout b;
    bar_layout(&b);
    if (on_bar(my)) return mx >= b.snd_x && mx < b.snd_x + CELL;
    if (pop.kind != P_SOUND) return false;
    struct pop_geo g;
    int at = popup_probe(&g);
    return at == SOUND_HIT_SLIDER || at == SOUND_HIT_MUTE;
}

static void pointer_button(int button, bool down)
{
    if (down) mbuttons |= button; else mbuttons &= ~button;
    /* a drag decides itself whether its release was refused (dnd_host_refused) */
    if (down) cursor_press(millis()); else if (!dnd_active()) cursor_release(millis());
    if (shield_input(IN_BUTTON, (uint32_t)button, 0, down)) return;
    if (down) { click.x = rmx; click.y = rmy; click.ms = millis(); }     /* a window may grow out of here */
    if (dnd_active()) {                             /* a drag has the pointer until its button goes up */
        if (!down && (unsigned)button == dnd_button()) dnd_release(mx, my, mods, input_injected);
        return;
    }
    if (winswitch_panel()) {                        /* a click on a cell chooses; no window gets anything */
        if (down && button == 1) winswitch_click(mx, my);
        return;
    }
    if (down) winswitch_abort();                    /* a click before the panel is up is an ordinary click */
    if (down && full_leader) { full_leader = false; fullscreen_leave(); }
    if (down) {
        im_reset();                                 /* a click may move the caret */
        if (full_id >= 0 && sign_at(mx, my) >= 0) {        /* opens who records; the app gets nothing of it */
            if (button == 1) {
                bool open = pop.kind == P_PRIVACY;
                pop.kind = open || trusted_shown() ? P_NONE : P_PRIVACY;
                pop.idx = sign_at(mx, my);
                scene_dirty = true;
            }
            return;
        }
        /* under a covering window the overlay is not painted, and what cannot be seen cannot be clicked */
        if (!screen_covered() && notify_press(mx, my, button)) { pop.kind = P_NONE; clippop_close(); scene_dirty = true; return; }      /* only one popup at a time */
        if (clippop_up()) { clip_popup_done(clippop_press(button, mx, my)); return; }    /* outside: it only closes */
        const struct win *under = on_bar(my) ? NULL : win_at(mx, my);
        if (!under || !is_overlay(under)) close_overlays();         /* a press elsewhere ends quick search */
        bool listed = pop.kind == P_WINLIST && on_dock(mx, my);      /* a press on the dock that closes a list */
        char listed_app[INST_APP_MAX];
        strlcpy(listed_app, pop.app, sizeof(listed_app));
        if (listed) {
            dock_now(&dquery);
            int i = dock_at(&dquery.plan, mx, my);
            listed = i >= 0 && i == dock_cell_of(&dquery, listed_app);
            pop.kind = P_NONE;
            scene_dirty = true;
        } else if (pop.kind != P_NONE || on_bar(my)) { if (bar_press(button)) return; }
        if (ending_button(button, true, mx, my)) return;
        if (dock_press(button, listed)) return;
        if (mods & WIN_MOD_LEADER && leader_press(button)) return;
        int edges = 0;
        struct win *w = button == 1 ? grip_at(mx, my, &edges) : NULL;
        if (w) {                                    /* an edge: this press is the server's, the app sees nothing */
            if (w->id != focus_id || order[norder - 1] != w->id) raise(w->id);
            resize_begin(w, edges, button);
            return;
        }
        w = win_at(mx, my);
        if (!w) {
            if (bar_press(button)) return;
            /* the empty desktop: no window keeps the focus, so that open menus close and no caret stays */
            set_focus(-1);
            return;
        }
        if (w->id != focus_id || order[norder - 1] != w->id) raise(w->id);
        if (my < w->y + title_h(w) && !in_strip(w, mx, my)) {
            if (button == 1) {
                int tb = tb_button(w, mx, my);
                if (tb == 0) request_close(w);
                else if (tb == 1) minimize_window(w);
                else if (tb == 2) toggle_maximize(w);
                /* the free part of a bar with tabs maximizes on a double click; counted apart from the
                 * app's own clicks (~id), so that a press on a tab is never the first of the two */
                else if (tabbed(w) && ptr_click_count(&pstate, &pcfg, button, ~w->id, mx, my, millis(), input_injected) == 2)
                    toggle_maximize(w);
                else if (!w->maxed) drag_begin(w);
            }
            return;
        }
        if (blocked(w)) return;                     /* the press only brought it and its guest forward */
        if (grab_id != w->id) grab_left = false;
        grab_id = w->id;
        if (button == 1) grab_left = true;
        grab_injected = input_injected;
        pointer_told(w);
        if (!input_injected) fs_pressed(&w->press, millis());
        /* key = click count: 2 for the second press of a double click, else 1 (measured here, for every app) */
        push_event(w, &(struct win_event){ .type = WIN_EV_MOUSE_DOWN, .button = (uint8_t)button, .mods = (uint8_t)mods,
                    .x = client_x(w), .y = client_y(w),
                    .key = (uint32_t)ptr_click_count(&pstate, &pcfg, button, w->id, mx, my, millis(), input_injected) });
    } else {
        if (dpress.down) { if (button == 1) dock_release(); return; }
        if (rs.id >= 0) { if (button == rs.button) resize_end(); return; }
        if (ending_button(button, false, mx, my)) return;
        struct win *d = by_id(drag_id);                     /* a drag ends: tell the app where the window is now */
        if (d && (d->x != drag_x0 || d->y != drag_y0))
            push_event(d, &(struct win_event){ .type = WIN_EV_MOVE, .x = d->x, .y = d->y });
        drag_id = -1;
        struct win *w = by_id(grab_id);
        if (w) push_event(w, &(struct win_event){ .type = WIN_EV_MOUSE_UP, .button = (uint8_t)button, .mods = (uint8_t)mods,
                    .x = client_x(w), .y = client_y(w) });
        if (button == 1) grab_left = false;
        if (!(mbuttons & 3)) grab_id = -1;
    }
}

/* ---- the middle button (button 3) ----
 * Only for apps: it goes to the window whose client area is under the pointer and does nothing else. No
 * focus change, no raise, no window drag or resize, and nothing on a title bar or on the system's own
 * surfaces. It is not in mbuttons, so no drag can start from it. */
static void middle_event(struct win *w, int type, uint32_t clicks)
{
    push_event(w, &(struct win_event){ .type = (uint8_t)type, .button = 3, .mods = (uint8_t)mods, .x = client_x(w),
                .y = client_y(w), .key = clicks });
}

static void middle_release(void)
{
    struct win *w = by_id(mid_id);
    mid_id = -1;
    if (w) middle_event(w, WIN_EV_MOUSE_UP, 0);
}

static void middle_button(bool down)
{
    if (!down) { middle_release(); return; }    /* always: the window that got the press is owed it */
    if (shield_input(IN_BUTTON, 3, 0, down)) return;
    if (mid_id >= 0 || dnd_active() || drag_id >= 0 || rs.id >= 0 || dpress.down || winswitch_panel()) return;
    winswitch_abort();
    if (full_leader) { full_leader = false; fullscreen_leave(); }
    struct win *w = pointed_window();
    if (!w) return;
    if (w->id == focus_id) im_reset();          /* the click may move the caret */
    mid_id = w->id;
    mid_injected = input_injected;
    pointer_told(w);
    middle_event(w, WIN_EV_MOUSE_DOWN,
                 (uint32_t)ptr_click_count(&pstate, &pcfg, 3, w->id, mx, my, millis(), input_injected));
}

/* Default of the hook in notify.h, for a notify.c that does not show hover */
__attribute__((weak)) bool notify_hover(int x, int y) { (void)x; (void)y; return false; }
__attribute__((weak)) bool notify_covers(int x, int y) { (void)x; (void)y; return false; }
__attribute__((weak)) void notify_paint_bell(struct gfx_surface *s, int ox, int oy) { (void)s; (void)ox; (void)oy; }
static bool note_hover;                 /* the notification overlay asked for a repaint after a pointer move */

static void pointer_move(void)
{
    cursor_moved(mx, mbuttons != 0, millis());
    if (shield_input(IN_MOVE, 0, 0, false)) return;
    pointer_hidden = false;
    if (!input_injected) real_move_ms = millis();
    if (winswitch_panel()) return;                  /* nothing under it sees the pointer */
    if (!screen_covered() && notify_hover(mx, my)) note_hover = true;
    hover_damage();
    if (dnd_active()) { dnd_pointer(mx, my, mods, input_injected); return; }    /* no window gets a move */
    if (clippop_up()) { clip_popup_done(clippop_move(mx, my)); return; }
    if (dpress.down) {                                         /* a press on the dock: a few pixels make it a drag */
        int dx = mx - dpress.x, dy = my - dpress.y;
        if (dpress.kind == DOCK_APP && dx * dx + dy * dy > 16) dpress.drag = true;
        if (dpress.drag) scene_dirty = true;
        return;
    }
    if (sound_drag && pop.kind == P_SOUND && (mbuttons & 1)) {
        struct pop_geo g;
        popup_probe(&g);
        sound_popup_drag(g.x, mx);
        scene_dirty = true;
        return;
    }
    sound_drag = false;
    if (pop.kind != P_NONE) {                                  /* redraw the popup only when its marked item changes */
        struct pop_geo before, after;
        popup_probe(&before);
        if (pop.sel >= 0) {                                     /* the pointer takes over from the keys */
            pop.sel = -1;
            pop_hot = -2;                                       /* draw again */
        }
        if (pop.kind == P_WINMENU && my < PANEL_H) {            /* hover over another menu of the bar switches to it */
            struct bar_layout b;
            bar_layout(&b);
            int m = bar_menu_at(&b, mx);
            if (m >= 0 && m != pop.idx) { open_bar_menu(pop.win_id, m); return; }
        }
        int hot = popup_probe(&after);
        if (hot != pop_hot || before.x != after.x) {
            pop_hot = hot;
            damage(before.x, before.y, before.w, before.h);
            damage(after.x, after.y, after.w, after.h);
        }
        return;
    }
    if (rs.id >= 0) {
        struct win *w = by_id(rs.id);
        if (!drag_moves) drag_moves = ptr_dragged(rs.mx, rs.my, mx, my);
        if (w && drag_moves && can_resize(w)) resize_move(w);
        return;
    }
    if (drag_id >= 0) {
        struct win *w = by_id(drag_id);
        if (w && !drag_moves) drag_moves = ptr_dragged(w->x + drag_dx, w->y + drag_dy, mx, my);
        if (w && drag_moves) {
            int was_x = w->x, was_y = w->y;
            damage_win(w);
            w->x = mx - drag_dx;
            w->y = my - drag_dy;
            keep_reachable(w);
            damage_win(w);
            for_each_win(g) {                           /* a guest, and its question, move with the window */
                if (!g->over || g->maxed) continue;
                const struct win *under = by_id(g->over);
                if (!(g->guest && g->over == w->id) && !(under && under->guest && under->over == w->id)) continue;
                damage_win(g);
                g->x += w->x - was_x;
                g->y += w->y - was_y;
                keep_reachable(g);                      /* its own title bar does not leave the screen */
                damage_win(g);
            }
        }
        return;
    }
    struct win *w = by_id(grab_id);
    if (!w) w = by_id(mid_id);                  /* a held button keeps the pointer's moves */
    const bool held = w != NULL;
    if (ending_pointer(mx, my) && !w) return;
    if (!w && full_id >= 0 && (sign_at(mx, my) >= 0 || note_at(mx, my))) return;
    if (!w) { w = win_at(mx, my); if (w && (!in_client(w, mx, my) || on_dock(mx, my))) w = NULL; }
    if (w && !blocked(w)) {
        if (held || in_client(w, mx, my)) pointer_told(w);
        push_event(w, &(struct win_event){ .type = WIN_EV_MOUSE_MOVE, .mods = (uint8_t)mods, .x = client_x(w),
                    .y = client_y(w) });
    }
}

/* ---- keyboard ----
 * evdev code -> keymap (include/keymap.h) -> input method (include/inputmethod.h) -> events for the focused
 * window. Auto-repeat is done here and only here (the device's own repeat events are ignored). */
static bool repeat_on = true;               /* setting keyboard.repeat */
static uint32_t repeat_delay_us = 400000u;  /* hold a key this long before it repeats (keyboard.repeat_delay_ms) ... */
static uint32_t repeat_period_us = 33333u;  /* ... then this often (keyboard.repeat_rate) */
static int caps_role;                       /* keyboard.caps_lock: 0 Caps Lock, 1 Ctrl, 2 Esc, 3 nothing */
static unsigned mods_left, mods_right;      /* per side, so releasing one Shift does not drop the other */
static bool numlock = true;                 /* caps is declared above compose(): the login screen shows it */
static bool leader_on_alt;                  /* setting keyboard.leader_alt: Alt and the logo key change places */
static bool leader_tap;                     /* Leader went down alone and nothing else has happened since */
static uint64_t held_since, held_last;


/* ---- quick search (docs/ui/search.md) ----
 * The box is a program of its own with one WIN_F_OVERLAY window. The display server starts it and asks it to
 * close: by its shortcut, by a press outside of it and when the screen is locked. */
#define SEARCH_APP "search"

/* Ask every overlay window to close; true when there was one */
static bool close_overlays(void)
{
    bool any = false;
    for_each_win(w) if (is_overlay(w)) { request_close(w); any = true; }
    return any;
}

static void toggle_search(void)
{
    if (pop.kind != P_NONE) { pop.kind = P_NONE; scene_dirty = true; }
    if (clippop_up()) { clippop_close(); scene_dirty = true; }
    for_each_win(w) if (is_overlay(w) && !strcmp(app_of(w), SEARCH_APP)) { request_close(w); return; }
    /* nothing opens over a question of the system */
    if (!gui_trusted_prompt_showing() && !trusted_shown() && sysimg_find(SEARCH_APP)) win_launch(SEARCH_APP);
}

/* A change of the Leader key drops the modifiers held: a key's release would not match its press. */
static void keyboard_settings_load(void)
{
    repeat_on = setting_get_int("keyboard.repeat", 1) != 0;
    repeat_delay_us = (uint32_t)setting_get_int("keyboard.repeat_delay_ms", 400) * 1000u;
    repeat_period_us = 1000000u / (uint32_t)setting_get_int("keyboard.repeat_rate", 30);
    static char shortcuts[256];
    if (setting_get_str("keyboard.shortcuts", shortcuts, sizeof(shortcuts)) < 0) shortcuts[0] = 0;
    hotkey_config(shortcuts);
    int role = setting_get_int("keyboard.caps_lock", 0);
    if (role != caps_role) {
        caps_role = role;
        caps = false;                                   /* no key is left to turn it off */
        mods = mods_left = mods_right = 0;
        held_code = -1;
    }
    bool on_alt = setting_get_int("keyboard.leader_alt", 0) != 0;
    if (on_alt == leader_on_alt) return;
    leader_on_alt = on_alt;
    mods = mods_left = mods_right = 0;
    leader_tap = false;
    winswitch_abort();
}

static uint32_t muted_until;            /* ticks: keys are dropped until then */
/* ---- the window and app shortcuts (include/hotkeys.h) ---- */

/* The window shortcuts act on: the focused one, or what it is a question over. NULL: none, or the desktop. */
static struct win *shortcut_window(void)
{
    struct win *w = by_id(focus_id);
    if (w) w = base_of(w);
    return w && !is_bottom(w) ? w : NULL;
}

/* The left (column 0) or right half of the work area, or with two halves all of it. It counts as maximised: restoring gives the
 * window the place it had. */
static void place_column(struct win *w, int column, int halves)
{
    if (!w->resizable || w->trusted || w->over) return;
    struct display_rect a = work_area(true);        /* what the dock leaves */
    int x = a.x0 + column * (a.x1 - a.x0) / 2, width = halves * (a.x1 - a.x0) / 2;
    struct anim_pose before = frame_pose(w);
    struct winanim_pic pic = may_transition(w) ? picture_of(w) : (struct winanim_pic){ 0 };
    if (!w->maxed) { w->rx = w->x; w->ry = w->y; w->rw = w->w; w->rh = w->h; w->maxed = true; }
    if (width < w->min_w) width = w->min_w;
    w->x = x + width > a.x1 ? a.x1 - width : x;
    w->y = a.y0;
    resize_client(w, width, a.y1 - a.y0 - top_h(w));
    transition_resize(w, ANIM_MAXIMIZE, before, pic);
}

static void show_desktop(void)
{
    for (int i = norder - 1; i >= 0; i--) {             /* minimising moves no window in the stack */
        struct win *w = i < norder ? by_id(order[i]) : NULL;
        if (w && !w->minimized && !is_bottom(w)) minimize_window(w);
    }
}

static void window_shortcut(enum hotkey k)
{
    if (admin_dialog_up() || confirm_dialog_up() || handoff_sheet_up()) return;       /* a question of the system is answered first */
    pop.kind = P_NONE;
    scene_dirty = true;
    struct win *w = shortcut_window();
    switch (k) {
    case HOTKEY_TERMINAL:   win_launch("terminal"); break;
    case HOTKEY_CLOSE:      if (w) request_close(by_id(focus_id)); break;
    case HOTKEY_QUIT:
        if (w) {
            char app[INST_APP_MAX];                 /* a forced close takes the window the name is in */
            strlcpy(app, app_of(w), sizeof(app));
            quit_app(app);
        }
        break;
    case HOTKEY_MINIMIZE:   if (w) minimize_window(w); break;
    case HOTKEY_HALF_LEFT:  if (w) place_column(w, 0, 1); break;
    case HOTKEY_HALF_RIGHT: if (w) place_column(w, 1, 1); break;
    case HOTKEY_MAXIMIZE:
        if (!w || w->trusted || w->over) break;
        if (!w->maxed) toggle_maximize(w);
        else place_column(w, 0, 2);                             /* from a half: the rest of the area too */
        break;
    case HOTKEY_RESTORE:    if (w && w->maxed) toggle_maximize(w); break;
    case HOTKEY_DESKTOP:    show_desktop(); break;
    default:                break;
    }
}

/* Leader+N: another window of the focused app, where its menu in the dock offers one */
static bool new_window_key(void)
{
    struct win *w = shortcut_window();
    if (!w || admin_dialog_up() || confirm_dialog_up() || handoff_sheet_up() || trusted_shown() || !offers_new_window(app_of(w), w)) return false;
    pop.kind = P_NONE;
    scene_dirty = true;
    win_launch(app_of(w));
    return true;
}

/* Leader pressed and let go with nothing in between: the start menu opens, or closes */
static void leader_tapped(void)
{
    if (session_shield() || admin_dialog_up() || confirm_dialog_up() || handoff_sheet_up()) return;
    if (pop.kind == P_START || pop.kind == P_APPS) pop.kind = P_NONE;
    else { popup_open(P_START); start_qn = 0; start_q[0] = 0; }
    scene_dirty = true;
}

/* ---- the window switcher (winswitch.h; docs/ui/window-switcher.md) ----
 * What it lists and what it may do is here; when and how is gui/winswitch.c. */
static bool switch_listed(const struct win *w)
{
    return w && w->used && !w->trusted && !is_bottom(w) && !is_overlay(w) && !w->recording &&
           !(w->flags & (WIN_F_COVER | WIN_F_POPUP | WIN_F_FLOATING)) &&
           base_of((struct win *)w) == w;           /* a question goes with its window */
}

static bool switch_private(const struct win *w)
{
    return kept_private(w) || w->text_mode == WIN_TEXT_PASSWORD || (w->stand && w->marked_once);
}

int winswitch_host_walk(int after)
{
    const struct win *from = after ? by_id(after) : NULL;
    for (const struct win *w = from ? from->next : after ? NULL : wins_first; w; w = w->next)
        if (switch_listed(w)) return w->id;
    return 0;
}

bool winswitch_host_window(int id, struct winswitch_window *out)
{
    const struct win *w = by_id(id);
    if (!switch_listed(w)) return false;
    struct app_info a;
    app_info(app_of(w), w, &a);
    gpu_pull_all(w);
    *out = (struct winswitch_window){ .id = id, .used = w->focused_at, .title = w->title, .app = app_of(w),
                                      .icon = a.icon, .private_window = switch_private(w),
                                      .pixels = w->stand ? w->stand : w->px,
                                      .w = w->stand ? w->stand_surf.w : w->surf.w,
                                      .h = w->stand ? w->stand_surf.h : w->surf.h };
    out->stride = out->w;
    return true;
}

int winswitch_host_current(void)
{
    struct win *w = by_id(focus_id);
    if (w) w = base_of(w);
    return switch_listed(w) ? w->id : -1;
}

bool winswitch_host_barred(void)
{
    return session_shield() || gui_trusted_prompt_showing() || trusted_shown() || ending_overlaps(0, 0, GUI_W, GUI_H);
}

bool winswitch_host_busy(void) { return mbuttons || dnd_active() || drag_id >= 0 || rs.id >= 0 || dpress.down; }

void winswitch_host_activate(int id)
{
    struct win *w = by_id(id);
    if (w && may_raise(w)) raise_app(w);        /* leaves another window's full screen (set_focus) */
    scene_dirty = true;
}

void winswitch_host_closed(bool drawn)
{
    held_code = -1;                             /* a Tab still held is not the window's */
    full_leader = false;
    if (drawn) scene_dirty = true;
}

/* The shortcut was taken: nothing of the system stays open over the windows */
static void switcher_started(void)
{
    if (pop.kind != P_NONE) { pop.kind = P_NONE; scene_dirty = true; }
    if (clippop_up()) { clippop_close(); scene_dirty = true; }
    close_overlays();
}

/* The panel's changed rectangles. Before the panel there is nothing to damage: that it is due composes a frame. */
static void switcher_damage(void)
{
    struct switcher_rect r[SWITCHER_DIRTY_MAX];
    for (int i = 0, n = winswitch_dirty(r); i < n; i++) damage(r[i].x, r[i].y, r[i].w, r[i].h);
}

/* From compose(), so that no frame of the composer reads the scene meanwhile: bring the composed scene up to
 * date, hide what may not be seen even blurred, and have the panel made of it. The flat fills are never shown:
 * this frame draws the panel and its backdrop over all of the scene. */
static void switcher_show(void)
{
    if (!scene_shown || winanim_active()) damage(0, 0, GUI_W, GUI_H);   /* moving windows are not in the scene */
    winanim_cancel_all();                       /* every window stands where it is from here on */
    if (composer_drop) composer_drop();
    leave_others(NULL);
    for (int i = 0; i < ndmg && full_id < 0; i++)                       /* the bar: all of it or nothing */
        if (dmg[i].y0 < PX(PANEL_H)) { damage(0, 0, GUI_W, PANEL_H); break; }
    for (int i = 0; i < ndmg; i++) compose_rect(dmg[i], 0);             /* only what changed since the last frame */
    for_each_win(w)
        if (!w->minimized && (switch_private(w) || is_overlay(w))) {
            const struct wgeo g = geo(w);
            const int scale = scene.scale;
            scene.scale = 0;
            gfx_fill_real(&scene, g.x, g.y, g.w, g.h, DS(SURFACE));
            scene.scale = scale;
        }
    winswitch_build(&scene);
    struct switcher_rect all[SWITCHER_DIRTY_MAX];
    winswitch_dirty(all);                       /* the whole screen: damaged here */
    damage(0, 0, GUI_W, GUI_H);                 /* also without a panel: the flat fills go */
}

/* System Settings is asking for a new shortcut (WIN_TEXT_SHORTCUT) and is where keys go. */
static bool recording_shortcut(void)
{
    struct win *w = by_id(focus_id);
    return w && w->text_mode == WIN_TEXT_SHORTCUT && !blocked(w) && !session_shield() && pop.kind == P_NONE && !clippop_up()
        && !winswitch_active();
}

/* A key that went down, or repeats. True if the system took it: then it does not repeat. */
static bool key_event(int code, bool down)
{
    bool repeat = down && held_code == code;
    if (down) click.ms = 0;                 /* what opens now was asked for by keys */
    if (down && code == 1 && dnd_active()) { dnd_cancel(); return true; }           /* Esc ends a drag, nothing else */
    /* The system's shortcuts (include/hotkeys.h) come before a popup, the input method and every window. The
     * table answers "ignored" while the login or lock screen is up. */
    bool to_overlay = (mods & WIN_MOD_LEADER) && (code == 28 || code == 96)        /* Enter, on either block */
        && by_id(focus_id) && is_overlay(by_id(focus_id)) && !session_shield();
    enum hotkey k = down && !to_overlay ? hotkey_match(code, mods, mods & WIN_MOD_LEADER, session_shield()) : HOTKEY_NONE;
    /* the switcher takes every key; only the lock and the log out act past it */
    if (winswitch_active() && k != HOTKEY_LOCK && k != HOTKEY_LOGOUT) return winswitch_key(code, down, mods);
    if (down && full_leader && k != HOTKEY_SWITCH && k != HOTKEY_SWITCH_BACK) {     /* see handle() */
        full_leader = false;
        fullscreen_leave();
    }
    if (recording_shortcut() && k != HOTKEY_LOCK && k != HOTKEY_LOGOUT) {
        if (down && !repeat && !input_injected)
            push_event(by_id(focus_id), &(struct win_event){ .type = WIN_EV_KEY, .key = WK_CODE + (uint32_t)code, .mods = (uint8_t)mods, .down = 1 });
        return true;
    }
    bool to_tab = false;        /* Leader+W handed to the app: once, or a repeat at the last tab closes the window */
    switch (k) {
    case HOTKEY_SWITCH: case HOTKEY_SWITCH_BACK:
        if (repeat || (int32_t)(muted_until - ticks) > 0) return true;
        winswitch_start(k == HOTKEY_SWITCH ? SWITCHER_NEXT : SWITCHER_PREV, mods, input_injected);
        if (!winswitch_active()) return true;
        full_leader = false;
        switcher_started();
        return false;                               /* Tab repeats while held */
    case HOTKEY_LOCK:    session_lock(); return true;
    case HOTKEY_LOGOUT:  if (session_logout && input_may(INPUT_ACT_LOGOUT)) ending_request(WIN_CLOSE_SIGN_OUT); return true;
    case HOTKEY_IGNORED: return true;
    case HOTKEY_CLIPBOARD: clip_popup_open(); return true;
    case HOTKEY_SEARCH:  if (!repeat) toggle_search(); return true;
    case HOTKEY_SHOT_BAR: case HOTKEY_SHOT_SCREEN: case HOTKEY_SHOT_AREA:     /* the Capture app, once per press */
        if (!repeat && !gui_trusted_prompt_showing())
            win_launch(k == HOTKEY_SHOT_BAR ? "capture bar" : k == HOTKEY_SHOT_SCREEN ? "capture screen" : "capture area");
        return true;
    case HOTKEY_NONE:    break;
    default:
        if (k == HOTKEY_MENU) {                     /* false: the key is the app's */
            if (!gui_trusted_prompt_showing() && !trusted_shown() && menus_key()) return true;
        } else if (k == HOTKEY_NEW_WINDOW) {        /* false: the key is the app's */
            if (new_window_key()) return true;
        } else if (k == HOTKEY_CLOSE && code == 17 && closes_tabs(by_id(focus_id)) && !blocked(by_id(focus_id)) && !clippop_up()) {
            if (pop.kind != P_NONE) { pop.kind = P_NONE; scene_dirty = true; }
            to_tab = true;
        } else if (k == HOTKEY_CLOSE_WINDOW) {      /* false: the key is the app's */
            if (closes_tabs(by_id(focus_id))) { window_shortcut(HOTKEY_CLOSE); return true; }
        } else if (k >= HOTKEY_DOCK_1 && k <= HOTKEY_DOCK_9) {
            if (!gui_trusted_prompt_showing() && !trusted_shown()) dock_key((int)(k - HOTKEY_DOCK_1));
            return true;
        } else {
            window_shortcut(k);
            return true;
        }
    }
    if (clippop_up()) {                             /* it takes every key */
        uint32_t key, ch;
        if (!down || !keymap_translate(code, mods, &key, &ch)) return false;
        clip_popup_done(clippop_key(key, ch, repeat));
        return key != WK_UP && key != WK_DOWN;      /* only the arrows repeat */
    }
    if (pop.kind != P_NONE) { if (down) popup_key(code); return false; }
    struct win *w = by_id(focus_id);
    uint32_t key, ch;
    unsigned held = mods | (to_overlay ? WIN_MOD_CTRL : 0);
    /* Leader+Enter reaches a focused overlay as Ctrl+Enter */
    if (!keymap_translate(code, held | (caps ? KM_CAPS : 0) | (numlock ? KM_NUM : 0), &key, &ch)) return false;
    if (shield_input(IN_KEY, key, ch, down)) return false;  /* no window and no input method sees the key */
    if ((int32_t)(muted_until - ticks) > 0) return false;   /* see gui_modal_closed() */
    if (!w && down) istat.key_nofocus++;
    if (!w || blocked(w)) return false;
    if (down && !input_injected && !repeat) fs_pressed(&w->press, millis());
    uint8_t told = (uint8_t)keymap_event_mods(held, key);
#ifdef INPUT_LATENCY
    if (down && lat.state == 0) { memset(&lat, 0, sizeof(lat)); lat.t0 = platform_time_us(); lat.state = 1; }
#endif
    if (down && w->text_mode == WIN_TEXT_NORMAL) {
        struct im_key in = { .key = key, .ch = ch, .mods = told };
        struct im_result r;
        if (im_filter(&in, &r)) {                   /* the input method took the key: type what it says */
            for (int i = 0; i < r.backspaces; i++) push_event(w, &(struct win_event){ .type = WIN_EV_KEY, .key = WK_BACKSPACE, .down = 1 });
            for (int i = 0; i < r.count && i < IM_TEXT_MAX; i++) push_event(w, &(struct win_event){ .type = WIN_EV_CHAR, .ch = r.text[i] });
            return to_tab;
        }
    }
#ifdef INPUT_TRACE      /* SOC_CFLAGS=-DINPUT_TRACE: log what each key press becomes */
    if (down) kprintf("[key] code=%d key=0x%x ch=0x%x mods=%u\n", code, (unsigned)key, (unsigned)ch, mods);
#endif
    /* Ctrl+V, Ctrl+Shift+V, Leader+V or Shift+Insert pressed by a person: the window may read the clipboard once */
    bool paste_v = key == 'v' && (told & (WIN_MOD_CTRL | WIN_MOD_ALT)) == WIN_MOD_CTRL;
    bool paste_insert = key == WK_INSERT && (told & (WIN_MOD_SHIFT | WIN_MOD_CTRL | WIN_MOD_ALT)) == WIN_MOD_SHIFT;
    if (down && !input_injected && !repeat && (paste_v || paste_insert)) paste_allow(w->id);
    if (key >= 0x100 || (mods & (WIN_MOD_CTRL | WIN_MOD_ALT | WIN_MOD_LEADER)))
        push_event(w, &(struct win_event){ .type = WIN_EV_KEY, .key = key, .mods = told, .down = down });
    if (ch && down) push_event(w, &(struct win_event){ .type = WIN_EV_CHAR, .ch = ch, .mods = told });
    return to_tab;
}

/* ---- injected input and trusted windows (include/win.h; docs/graphics/gui.md, "Injected input and trusted windows") ----
 * win_inject() only appends to inj_q. The display server task takes the entries out in inject_drain() and
 * gives each one to handle() with input_injected set, so injected input takes the same path as device input
 * and push_event() marks what it produces. */
#define INJ_Q        64             /* injected events that can wait for the display server */
#define INJ_POINTER  0x100          /* private vinput_event type: injected pointer position, code = x, value = y (pixels) */
static struct win_inject inj_q[INJ_Q];
static volatile uint32_t inj_h, inj_t;      /* changed with interrupts off */
static volatile uint32_t inj_dropped;
static unsigned inj_mods, inj_buttons;      /* modifiers and pointer buttons held by injected input */
#ifdef INPUT_INJECT_TEST            /* knobs of the test image (tools/inject-test.py), see win.h */
int win_test_session = SESSION_ACTIVE, win_test_not_system;
#endif

/* Weak defaults of the two policy hooks declared in include/sandbox.h. Where apps are processes,
 * kernel/sandbox.c defines both and these are not linked; they serve the builds without the process layer. */
__attribute__((weak)) bool win_caller_is_system(void)
{
    const struct proc *p = proc_current();
    return !p || p->is_system;              /* kernel code, or a process from the read-only system image */
}

__attribute__((weak)) bool win_inject_allowed(int caller_uid) { return caller_uid == 0 && win_caller_is_system(); }

bool input_may(int action)
{
    if (!input_injected || action == INPUT_ACT_LOCK) return true;
    inj_dropped++;
    return false;
}

/* Would a pointer event at (x, y) reach a trusted window? One is under the pointer, holds the pointer grab, is
 * being dragged, owns the open menu, or belongs to the chip under the pointer in the top bar. */
static bool pointer_on_trusted(int x, int y)
{
    struct win *w = win_at(x, y);
    if (w && stays_above(w)) return true;
    if ((w = by_id(grab_id)) && stays_above(w)) return true;
    if ((w = by_id(mid_id)) && stays_above(w)) return true;
    if ((w = by_id(drag_id)) && stays_above(w)) return true;
    return false;
}

/* The policy for injected input, asked by handle() before anything else looks at the event. A blocked event is
 * dropped whole: no hit-testing, no focus change, no raise, no drag, no popup, no event to any window. Blocked:
 * everything while the session is not active; a key while any trusted window is on screen; a pointer event
 * that would reach a trusted window (a move is judged by where it goes). */
static bool inject_blocked(const struct vinput_event *e)
{
    if (!input_injected) return false;
    bool blocked;
    /* no program types a password, or reads or uses the clipboard history */
    if (session_state() != SESSION_ACTIVE || admin_dialog_up() || handoff_sheet_up() || clippop_up()) blocked = true;
    else if (e->type == 1 && e->code < 0x100) {
        blocked = false;
        for_each_win(w) if (w->trusted && !w->minimized) blocked = true;
    }
    else if (e->type == INJ_POINTER) blocked = pointer_on_trusted(UNPX(e->code), UNPX((int)e->value));
    else blocked = pointer_on_trusted(mx, my);
    if (blocked) {
        inj_dropped++;
        mods = 0;                                   /* during inject_drain() these are the injected modifiers */
        if (inj_buttons) {                          /* the release may never come: let go without telling anyone */
            if (inj_buttons & dnd_button()) dnd_cancel();
            if (inj_buttons & 4 && mid_injected) mid_id = -1;
            mbuttons &= ~(int)inj_buttons;
            inj_buttons = 0;
            drag_id = rs.id = -1;
            if (!(mbuttons & 1)) grab_left = false;
            if (!(mbuttons & 3)) grab_id = -1;
        }
    } else if (e->type == 1 && e->code >= 0x110 && e->code <= 0x112) {
        unsigned b = 1u << (e->code - 0x110);       /* one bit for each of left, right, middle */
        if (e->value) inj_buttons |= b; else inj_buttons &= ~b;
    }
    return blocked;
}

/* A pointer parked by injected input. While the last pointer move was an injected one, the person at the
 * machine has not put the pointer where it is. A trusted window (a permission prompt) may open under it, and
 * a real click made without looking would answer the prompt. So a real button press on a trusted window is
 * dropped, together with its release, until the pointer has really been moved: no event, no focus change,
 * no raise, no drag. Ordinary windows and real keys are not affected. These drops are not counted in
 * win_inject_dropped(): the count is read by the injector and would tell it that somebody is clicking. */
static bool pointer_parked;                 /* the last pointer move was injected */
static unsigned parked_swallowed;           /* real buttons whose press was dropped: their release goes too */

/* The pointing device reported motion (absolute or relative): the pointer is where its user put it */
static void pointer_device_moved(void) { pointer_parked = false; }

/* A real button event; true if it must be dropped */
static bool parked_click(unsigned button, bool down)
{
    if (input_injected) return false;
    if (!down) {
        bool was = (parked_swallowed & button) != 0;
        parked_swallowed &= ~button;
        return was;
    }
    struct win *w = pointer_parked ? win_at(mx, my) : NULL;
    if (!(w && stays_above(w)) && !(pointer_parked && (handoff_sheet_up() || ending_overlaps(mx, my, 1, 1)))) return false;
    parked_swallowed |= button;
    return true;
}

/* Put the pointer on a real pixel of the screen; true when it moved */
static bool pointer_set(int x, int y)
{
    if (x == rmx && y == rmy) return false;
    rmx = x; rmy = y;
    mx = UNPX(x); my = UNPX(y);
    if (mx > GUI_W - 1) mx = GUI_W - 1;     /* the last real column or row can lie past the last logical one */
    if (my > GUI_H - 1) my = GUI_H - 1;
    return true;
}

/* Scrolling of `lines` wheel steps (positive = up) to whoever takes it. px: the same in logical pixels, of a
 * trackpad, 0 from a wheel; wheel: the direction as the device reported it, for the volume. */
static void scroll_window(int lines, int px, int wheel)
{
    if (lines && winswitch_active()) { winswitch_wheel(lines); lines = 0; px = 0; }
    if (lines && clippop_up()) { clip_popup_done(clippop_scroll(lines)); lines = 0; px = 0; }
    if (lines && on_speaker()) { sound_volume_step(wheel); scene_dirty = true; lines = 0; px = 0; }
    if (lines && popup_scroll(lines)) { lines = 0; px = 0; }
    struct win *w = (!lines && !px) || (lines && !screen_covered() && notify_scroll(mx, my, lines)) || (full_id >= 0 && note_at(mx, my))
                    || ending_overlaps(mx, my, 1, 1) || on_dock(mx, my) ? NULL : win_at(mx, my);
    if (w && !blocked(w) && (!tabbed(w) || in_client(w, mx, my)))
        push_event(w, &(struct win_event){ .type = WIN_EV_SCROLL, .mods = (uint8_t)mods, .x = px, .y = lines });
}

/* A trackpad's scrolling and the momentum after it */
static void scroll_deliver(int lines, int px)
{
    if ((lines || px) && !shield_input(IN_SCROLL, (uint32_t)(lines > 0 ? 1 : lines < 0 ? -1 : 0), 0, false))
        scroll_window(lines, px, lines > 0 ? 1 : -1);
}

static void handle_one(const struct vinput_event *e);

/* A trackpad's state or gesture (trackpad.h) */
static void trackpad_event(const struct vinput_event *e)
{
    bool on = e->value != 0;
    if (e->code == TRACKPAD_CODE_TOUCH) {
        if (on) { trackpad_stop(&scroller); tprem[0] = tprem[1] = 0; }
        return;
    }
    if (e->code == TRACKPAD_CODE_SCROLLING) {
        if (!on) trackpad_release(&scroller, e->us);
        return;
    }
    if (!on) return;                                        /* gestures act on the press */
    leader_tap = false;
    if (e->code == TRACKPAD_CODE_TAP || e->code == TRACKPAD_CODE_TAP2) {     /* a click of the button meant */
        if (!tcfg.tap) return;
        struct vinput_event b = { .type = 1, .code = e->code == TRACKPAD_CODE_TAP ? 0x110 : 0x111, .value = 1,
                                  .kind = VINPUT_TRACKPAD, .us = e->us };
        handle_one(&b);
        b.value = 0;
        handle_one(&b);
        return;
    }
    if (winswitch_host_barred()) return;                    /* the lock, a question of the system */
    switch (e->code) {
    case TRACKPAD_CODE_SWIPE_UP:                            /* the window switcher, which stays */
        if (!winswitch_active()) winswitch_start(SWITCHER_NEXT, 0, false);
        break;
    case TRACKPAD_CODE_SWIPE_DOWN:
        if (winswitch_active()) winswitch_abort();
        else window_shortcut(HOTKEY_DESKTOP);
        break;
    case TRACKPAD_CODE_SWIPE_LEFT:
    case TRACKPAD_CODE_SWIPE_RIGHT: {                       /* the window used before, or the one used longest ago */
        enum switcher_step step = e->code == TRACKPAD_CODE_SWIPE_LEFT ? SWITCHER_NEXT : SWITCHER_PREV;
        if (winswitch_active()) winswitch_key(step == SWITCHER_NEXT ? 106 : 105, true, mods);
        else {
            winswitch_start(step, WIN_MOD_LEADER, false);
            winswitch_mods(0, false);                       /* nothing is held: choose at once */
        }
        break;
    }
    }
    scene_dirty = true;
}

/* Every event of every input device passes through here (auto-repeat in the main loop replays a key that
 * did). The session shortcuts are in key_event(); the hand-off to the login and lock screen is shield_input(). */
static void handle_one(const struct vinput_event *e)
{
    static int ax = -1, ay = -1;
    /* Always first. From here on input_injected (true: the event came from win_inject(), false: from a device)
     * is what any code on this path may test to tell the two apart. */
    if (inject_blocked(e)) return;
    if (!input_injected && session_input_seen) session_input_seen();     /* for the idle lock */
    if (!input_injected && ((e->type == 1 && e->value == 1) || e->type == 2 || e->type == 3)) real_input();
    if (e->type == 1 && e->kind == VINPUT_TRACKPAD && e->code >= TRACKPAD_CODE_FIRST && e->code <= TRACKPAD_CODE_LAST) {
        trackpad_event(e);                                /* not a key: no app sees it, and it is no press */
        return;
    }
    if (!input_injected && e->type == 1 && e->value == 1) { real_press_ms = millis(); trackpad_stop(&scroller); }
    /* to the pointer settings (include/pointer.h): injected events are not scaled, reversed or swapped, and
     * their clicks are counted apart from real ones */
    const bool injected = input_injected;
    if (e->type == 3) {                                   /* EV_ABS */
        pointer_device_moved();
        if (e->code == 0) ax = ptr_abs(e->value, screen_w);
        else if (e->code == 1) ay = ptr_abs(e->value, screen_h);
    } else if (e->type == 2 && e->code < 2) {             /* EV_REL x, y: a relative pointer (a mouse) */
        if (e->code == 0) rel_x += (int)e->value; else rel_y += (int)e->value;
        pointer_device_moved();                           /* a real device moved the pointer */
        rel_pending = true;
        if (e->kind != VINPUT_TRACKPAD) rel_seen = true;
    } else if (e->type == 0 && lock_id >= 0 && !injected) { /* EV_SYN, the pointer locked: the move to the game */
        int dx = rel_x, dy = rel_y;
        if (!rel_pending && ax >= 0 && ay >= 0) {
            dx = ax - lock_ax; dy = ay - lock_ay;
            lock_ax = ax; lock_ay = ay;
        }
        rel_x = rel_y = 0;
        rel_pending = false;
        if (e->kind == VINPUT_TRACKPAD) { dx /= 5; dy /= 5; }   /* finger travel to about a mouse's counts */
        raw_motion(dx, dy);
    } else if (e->type == 0) {                            /* EV_SYN: apply the pointer position */
        if (rel_pending) {                                /* relative motion: mouse.speed and mouse.acceleration, kept on the screen */
            if (e->kind == VINPUT_TRACKPAD) {             /* finger travel: the trackpad's own speed and curve */
                ptr_moved(&tpstate, &pcfg, rel_x, rel_y, e->us);
                int x = rmx + trackpad_pointer(&tprem[0], rel_x, tpstate.rate, tcfg.speed, screen_w);
                int y = rmy + trackpad_pointer(&tprem[1], rel_y, tpstate.rate, tcfg.speed, screen_w);
                ax = x < 0 ? 0 : x >= screen_w ? screen_w - 1 : x;
                ay = y < 0 ? 0 : y >= screen_h ? screen_h - 1 : y;
            } else {
                if (!injected) ptr_moved(&pstate, &pcfg, rel_x, rel_y, platform_time_us());
                ax = ptr_move(&pstate, &pcfg, 0, rmx, rel_x, screen_w, injected);
                ay = ptr_move(&pstate, &pcfg, 1, rmy, rel_y, screen_h, injected);
            }
            rel_x = rel_y = 0;
            rel_pending = false;
        }
        if (ax >= 0 && ay >= 0 && pointer_set(ax, ay)) pointer_move();
    } else if (e->type == INJ_POINTER) {                  /* injected position in pixels; the device's (ax, ay) is kept */
        pointer_parked = true;
        if (pointer_set(e->code, (int)e->value)) pointer_move();
    } else if (e->type == 2 && e->code == 8) {            /* REL_WHEEL: mouse.scroll_speed, mouse.natural_scroll */
        leader_tap = false;
        if (e->kind == VINPUT_TRACKPAD) {                 /* finger travel: pixels, and the steps they make */
            int px = trackpad_scroll(&scroller, (int)e->value, tcfg.natural, pcfg.scroll_speed, e->us);
            scroll_deliver(trackpad_lines(&scroller, px), px);
            return;
        }
        trackpad_stop(&scroller);
        int lines = shield_input(IN_SCROLL, (uint32_t)(int32_t)e->value, 0, false) ? 0 : ptr_scroll(&pstate, &pcfg, (int)e->value, injected);
        scroll_window(lines, 0, (int)e->value);
    } else if (e->type == 1) {                            /* EV_KEY */
        int c = leader_on_alt ? keymap_swap_leader(e->code) : e->code;
        if (c == 58 && caps_role) {                       /* keyboard.caps_lock */
            if (caps_role == 3) return;
            c = caps_role == 1 ? 29 : 1;                  /* left Ctrl, Esc */
        }
        bool down = e->value != 0;
        unsigned m = keymap_modifier(c);
        if (down && m != KM_LEADER && e->value != 2) leader_tap = false;     /* a key or a button: no tap */
        if (down && !injected && (c == 1 || m == KM_LEADER)) pointer_lock_end();    /* Esc or Super: the pointer is free */
        if (c == 0x110 || c == 0x111) {                   /* left, right: mouse.swap_buttons decides which is primary */
            int raw = c == 0x110 ? 1 : 2;
            if (!parked_click(raw, down)) {               /* dropped: see pointer_parked */
                int button = ptr_button(&pstate, &pcfg, raw, down, injected);
                if (button) pointer_button(button, down);
            }
        }
        else if (c == 0x112) {                            /* middle: never swapped */
            if (!parked_click(4, down)) middle_button(down);
        }
        else if (m) {
            if (e->value == 2) return;
            if (input_injected) { if (down) mods |= m; else mods &= ~m; }  /* kept apart, see inject_drain() */
            else {
                unsigned *side = (c == 54 || c == 97 || c == 100 || c == 126) ? &mods_right : &mods_left;
                if (down) *side |= m; else *side &= ~m;
                mods = mods_left | mods_right;
            }
            if (dnd_active()) dnd_pointer(mx, my, mods, input_injected);
            if (!down) winswitch_mods(mods, input_injected);   /* letting go chooses the window */
            if (m != KM_LEADER) return;
            /* Leader ends full screen, but not at once: Leader+Tab shows the switcher over it. It ends when
             * Leader is let go, or with the next other key or button */
            if (down && full_id >= 0) { full_leader = true; leader_tap = false; return; }
            if (!down && full_leader && !(mods & KM_LEADER)) { full_leader = false; fullscreen_leave(); }
            if (down) leader_tap = mods == KM_LEADER && !mbuttons && !winswitch_active() && !recording_shortcut();
            else if (leader_tap && !(mods & KM_LEADER)) { leader_tap = false; leader_tapped(); }
        }
        else if (e->value == 2) { }                       /* the device's own repeat: ours is the only one */
        else if (c == 58) { if (down) { caps = !caps; scene_dirty = true; } }     /* the login screen shows it */
        else if (c == 69) { if (down) numlock = !numlock; }
        else if (c >= 113 && c <= 115 && sound_gui_present()) {     /* mute, volume down, volume up */
            if (down) {
                if (c == 113) sound_mute_toggle();
                else sound_volume_step(c == 115 ? 1 : -1);
                scene_dirty = true;
            }
        }
        else if (c == 224 || c == 225) {                  /* brightness down, up */
            int now = down ? display_brightness(-1) : -1;
            if (now >= 0) {
                int to = now + (c == 225 ? 6 : -6);
                display_brightness(to < 0 ? 0 : to > 100 ? 100 : to);
            }
        }
        else if (c >= 163 && c <= 165) {                  /* next, play or pause, previous: what plays, never a window */
            if (down) media_send(c == 163 ? MEDIA_NEXT : c == 164 ? MEDIA_PLAY_PAUSE : MEDIA_PREVIOUS);
        }
        else if (c < 0x100) {
            if (down) guiperf_key(platform_time_us());
            bool taken = key_event(c, down);
            if (input_injected) { }                       /* injected keys do not auto-repeat */
            else if (down) { held_code = taken ? -1 : c; held_since = held_last = platform_time_us(); }
            else if (held_code == c) held_code = -1;
        }
    }
}

/* One raw event: what it causes reaches the apps with the time the device delivered it (win_event.time_us) */
static void handle(const struct vinput_event *e)
{
    input_us = e->us;
    handle_one(e);
    input_us = 0;
}

void gui_media_wake(int pid, uint32_t serial)
{
    rmutex_lock(&lock);
    for_each_win(w)
        if (w->owner == pid && w->owner_serial == serial) push_event(w, &(struct win_event){ .type = WIN_EV_MEDIA });
    rmutex_unlock(&lock);
}

int win_inject(const struct win_inject *ev)
{
    if (!ready) return WIN_INJ_NODISPLAY;
    if (!ev) return WIN_INJ_BAD;
    struct win_inject in = *ev;                     /* check the copy that is queued */
    bool ok = false;
    switch (in.type) {
    case WIN_INJ_POINTER: ok = in.x >= 0 && in.x < screen_w && in.y >= 0 && in.y < screen_h; break;
    case WIN_INJ_BUTTON:  ok = in.code >= 1 && in.code <= 3 && in.down <= 1; break;
    case WIN_INJ_KEY:     ok = in.code >= 1 && in.code < 0x100 && in.down <= 1; break;
    case WIN_INJ_SCROLL:  ok = in.y >= -100 && in.y <= 100 && in.y != 0; break;
#ifdef INPUT_INJECT_TEST
    case WIN_INJ_TEST_MAY: ok = true; break;
#endif
    }
    if (!ok) return WIN_INJ_BAD;
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    if (!win_inject_allowed(me->uid)) return WIN_INJ_DENIED;
    irq_state_t f = arch_irq_save();
    bool full = inj_h - inj_t >= INJ_Q;
    if (!full) { inj_q[inj_h % INJ_Q] = in; inj_h++; }
    arch_irq_restore(f);
    gui_wake();
    return full ? WIN_INJ_FULL : 0;
}

uint32_t win_inject_dropped(void) { return inj_dropped; }

/* Handle what win_inject() queued. Called by the display server task with the lock held, next to the device
 * input. Injected keys see only the modifiers that were injected, and device keys never see those. The
 * session state is checked per event at this point (inject_blocked), so what was queued before a lock is
 * dropped here and never replayed after the unlock. */
static void inject_drain(void)
{
    uint32_t n = inj_h - inj_t;                     /* later arrivals wait for the next round */
    if (!n) return;
    input_injected = true;
    mods = inj_mods;
    while (n--) {
        irq_state_t f = arch_irq_save();
        struct win_inject in = inj_q[inj_t % INJ_Q];
        crypto_wipe(&inj_q[inj_t % INJ_Q], sizeof(inj_q[0]));      /* handled or dropped: the entry does not stay behind */
        inj_t++;
        arch_irq_restore(f);
        struct vinput_event e = { 0 };
        if (in.type == WIN_INJ_POINTER) { e.type = INJ_POINTER; e.code = (uint16_t)in.x; e.value = (uint32_t)in.y; }
        else if (in.type == WIN_INJ_BUTTON) { e.type = 1; e.code = (uint16_t)(0x10F + in.code); e.value = in.down; }
        else if (in.type == WIN_INJ_KEY) { e.type = 1; e.code = in.code; e.value = in.down; }
        else if (in.type == WIN_INJ_SCROLL) { e.type = 2; e.code = 8; e.value = (uint32_t)in.y; }
#ifdef INPUT_INJECT_TEST
        else {                                      /* what input_may() answers while injected input is handled */
            kprintf("[inject-test] may restart=%d shutdown=%d logout=%d lock=%d\n", input_may(INPUT_ACT_RESTART),
                    input_may(INPUT_ACT_SHUTDOWN), input_may(INPUT_ACT_LOGOUT), input_may(INPUT_ACT_LOCK));
            continue;
        }
#endif
        handle(&e);
    }
    inj_mods = mods;
    mods = mods_left | mods_right;
    input_injected = false;
}

int win_set_trusted(int id)
{
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    int r = -1;
    if (w) {
        const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
        bool system = win_caller_is_system();
#ifdef INPUT_INJECT_TEST
        if (win_test_not_system) system = false;
#endif
        if (!system || is_bottom(w) || w->flags & WIN_F_TITLE_TABS || w->owner != me->id || w->owner_serial != me->serial) r = WIN_ERR_PERM;
        else {
            if (!w->trusted) {                  /* raise: above everything, focused, whole screen redrawn */
                gpu_pull_all(w);                /* only its own pixels from now on */
                gpu_drop(w);
                w->trusted = true;
                paste_end();                    /* no paste outlives a question of the system */
                chips_update(w->owner, w->owner_serial);
                dnd_cancel();                   /* a question of the system ends a drag */
                if (is_menu(pop.kind)) pop.kind = P_NONE;      /* no menu over a question of the system */
                dpress.down = false;
                clippop_close();
                transition_end_all();           /* nothing moves over a question, and it appears at once */
                fullscreen_leave();             /* and no window covers the screen */
                w->x = (GUI_W - w->w) / 2;      /* a question of the system is asked in the middle of the screen */
                w->y = (GUI_H - (w->h + top_h(w))) / 2;
                clamp_pos(w);
                raise(id);
            }
            r = 0;                                              /* marked already: asking again changes nothing */
        }
    }
    unlock_and_wake();
    return r;
}

bool win_trusted_showing(struct win_rect *out)
{
    bool found = false;
    rmutex_lock(&lock);
    for (int i = norder - 1; i >= 0 && !found; i--) {
        const struct win *w = by_id(order[i]);
        if (!w || !stays_above(w) || w->minimized) continue;
        found = true;
        if (out) *out = (struct win_rect){ w->x, w->y, w->w, w->h + top_h(w) };
    }
    rmutex_unlock(&lock);
    return found;
}

/* ---- screen capture ---- */
/* May the calling task read the screen? Weak: the sandbox can replace it (for a remote user:
 * sbx_remote_allowed(caller_uid, SBX_SCREEN)). Default: system callers only. */
__attribute__((weak)) bool win_screenshot_allowed(int caller_uid)
{
#ifdef INPUT_INJECT_TEST
    if (win_test_not_system) return false;
#endif
    return win_caller_is_system();
}

static void capture_fill(uint32_t *dst, int pitch, int x0, int y0, int x1, int y1)
{
    for (int y = y0; y < y1; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)dst + (size_t)y * (size_t)pitch);
        for (int x = x0; x < x1; x++) row[x] = WIN_SHOT_BLANK;
    }
}

/* Is the content of w kept out of a capture: a window its app marked private (kept_private(), and a held picture
 * that may be from while it was marked). `strict`: trusted windows too. */
static bool capture_private(const struct win *w, bool strict)
{
    if (w->stand && w->marked_once) return true;
    return kept_private(w) && (strict || !stays_above(w));
}

/* The privacy shield: the ONE place that decides what a capture of the screen must not show. Every capture
 * path calls it on its copy before the lock is released. dst holds w x h pixels copied from the screen at
 * (x0, y0). The whole frame of a private window is a flat block for every caller. A remote capture
 * (WIN_SHOT_REMOTE) and a capture by an app (CAP_APP: win_capture) get the same for every trusted window; a
 * remote capture is all flat while the session is not active (an app is refused then, before any copy). Only
 * win_screenshot() without the flag, which no process can reach, still shows trusted windows. */
#define CAP_APP 0x80000000u         /* internal flag of win_capture(): never accepted from a caller */
static void capture_shield(uint32_t *dst, int pitch, int w, int h, int x0, int y0, uint32_t flags)
{
    bool strict = flags & (WIN_SHOT_REMOTE | CAP_APP);
    if ((flags & WIN_SHOT_REMOTE) && (session_state() != SESSION_ACTIVE || admin_dialog_up())) {
        capture_fill(dst, pitch, 0, 0, w, h);
        return;
    }
    for_each_win(wn) {
        if (wn->minimized || !capture_private(wn, strict)) continue;
        struct display_rect r = win_bounds(wn);
        r.x0 -= x0; r.x1 -= x0; r.y0 -= y0; r.y1 -= y0;
        if (rect_clip(&r, (struct display_rect){ 0, 0, w, h })) capture_fill(dst, pitch, r.x0, r.y0, r.x1, r.y1);
    }
}

/* Take the lock once the scene holds a finished picture of everything on screen. While a redraw is pending
 * (scene_dirty or damage) the scene could show a window where it no longer is, and with a layer per window it is
 * not whole at all, so this waits, without the lock, for the display server task to compose. A moving window is
 * left to the composer: a capture gets it drawn where it ends up (*redrawn; capture_unlock() puts the scene
 * back). False (lock not held) after about half a second of unfinished frames. */
static bool capture_lock(bool *redrawn)
{
    for (int tries = 0; ; tries++) {
        rmutex_lock(&lock);
        if (layered || direct) {    /* have the next frame composed without layers, into the scene */
            shot_wanted = true;
            scene_dirty = true;
        } else if (scene_shown && !scene_dirty && !ndmg) {
            if (!(apart && winanim_active() && (pop.kind != P_NONE || clippop_up()))) break;
            winanim_cancel_all();       /* a popup is drawn by the display server task only: nothing moves */
            scene_dirty = true;
        }
        unlock_and_wake();      /* a frame is wanted */
        if (tries == 50) { shot_wanted = false; return false; }
        task_sleep(10);
    }
    *redrawn = apart && winanim_active();
    if (*redrawn) scene_redraw(false);
    return true;
}

static void capture_unlock(bool redrawn)
{
    if (redrawn) scene_redraw(true);        /* nothing was shown meanwhile: the lock is held */
    shot_wanted = false;
    unlock_and_wake();
}

/* The bell is painted over the scene only while the frame is on its way to the display, so a picture of the
 * screen gets it here: the bell alone, never a card. None when the bar is not on screen. */
static void capture_bell(uint32_t *dst, int pitch, int w, int h, int x0, int y0)
{
    if (session_shield() || gui_trusted_prompt_showing() || screen_covered() || winswitch_panel()) return;
    struct gfx_surface s;
    gfx_surface_init(&s, dst, w, h, pitch / 4);
    if (ui_pct != 100) {            /* a view whose origin is the screen's: the crop's one is in real pixels */
        s.px = dst - ((ptrdiff_t)y0 * s.stride + x0);
        s.cx0 = x0; s.cy0 = y0; s.cx1 = s.w = x0 + w; s.cy1 = s.h = y0 + h;
        gfx_set_scale(&s, ui_pct);
        x0 = y0 = 0;
    }
    notify_paint_bell(&s, x0, y0);
}

/* Copy the screen rectangle x0 <= x < x1, y0 <= y < y1 (screen pixels, clipped to the screen) of the composed
 * picture into dst (XRGB8888, pitch bytes per row, room for dst_w x dst_h pixels), top left aligned and
 * clipped to the smaller size. The source is the back buffer "scene", never the framebuffer, and only a finished
 * picture of it (capture_lock). The lock is held for the copy and the shield. */
static int capture_rect(uint32_t *dst, int pitch, int dst_w, int dst_h, int x0, int y0, int x1, int y1, uint32_t flags)
{
    struct display_rect r = { x0, y0, x1, y1 };
    if (!rect_clip(&r, (struct display_rect){ 0, 0, screen_w, screen_h })) return WIN_SHOT_BAD;
    int w = r.x1 - r.x0 < dst_w ? r.x1 - r.x0 : dst_w, h = r.y1 - r.y0 < dst_h ? r.y1 - r.y0 : dst_h;
    bool redrawn;
    if (!capture_lock(&redrawn)) return WIN_SHOT_BUSY;
    for (int y = 0; y < h; y++)
        memcpy((uint8_t *)dst + (size_t)y * (size_t)pitch, &scene.px[(r.y0 + y) * scene.stride + r.x0], (size_t)w * 4);
    capture_bell(dst, pitch, w, h, r.x0, r.y0);
    capture_shield(dst, pitch, w, h, r.x0, r.y0, flags);
    capture_unlock(redrawn);
    return 0;
}

int win_screenshot(uint32_t *dst, int dst_pitch, int dst_w, int dst_h, uint32_t flags)
{
    if (!ready) return WIN_SHOT_NODISPLAY;
    if (!dst || dst_w <= 0 || dst_h <= 0 || dst_pitch < 4 || dst_pitch / 4 < dst_w || (dst_pitch & 3) ||
        (flags & ~(uint32_t)WIN_SHOT_REMOTE)) return WIN_SHOT_BAD;
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    if (!win_screenshot_allowed(me->uid)) return WIN_SHOT_DENIED;
    return capture_rect(dst, dst_pitch, dst_w, dst_h, 0, 0, screen_w, screen_h, flags);
}

/* ---- capture for apps: the screen, a rectangle of it, or one window (include/win.h, "Capture") ---- */
/* May the calling task capture the screen? Weak: kernel/sandbox.c replaces it where apps are processes (the
 * system and the apps that hold Screen Recording, never behind a locked screen). */
__attribute__((weak)) bool win_capture_allowed(int caller_uid)
{
    (void)caller_uid;
#ifdef INPUT_INJECT_TEST
    if (win_test_not_system) return false;
#endif
    return win_caller_is_system() && session_state() == SESSION_ACTIVE;
}

/* Can this window be captured or listed for the caller? Not a minimized one (nothing of it is on screen), and
 * never a trusted or private one. */
static bool capturable(const struct win *w) { return w && !w->minimized && !capture_private(w, true); }

/* What the checks of every capture come to, asked again on each call: the hook (the caller's rights and the
 * session as the sandbox sees them), then, under the lock, the session and the prompts the display server
 * draws itself. 0, or the WIN_CAP_* refusal. */
static int capture_refused(void)
{
    if (session_state() != SESSION_ACTIVE || gui_trusted_prompt_showing()) return WIN_CAP_LOCKED;
    return 0;
}

int win_capture(const struct win_capture_req *req, uint32_t *dst, int dst_pitch, int dst_w, int dst_h,
                struct win_capture_info *out)
{
    if (out) *out = (struct win_capture_info){ 0, 0 };
    if (!ready) return WIN_CAP_NODISPLAY;
    if (!req || req->size != sizeof(*req) || req->source > WIN_CAP_RECT || req->flags) return WIN_CAP_BAD;
    if (dst_w < 0 || dst_h < 0 || (!dst && (dst_w || dst_h))) return WIN_CAP_BAD;
    if (dst && (dst_w == 0 || dst_h == 0 || dst_pitch < 4 || dst_pitch / 4 < dst_w || (dst_pitch & 3))) return WIN_CAP_BAD;
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    if (!win_capture_allowed(me->uid)) return WIN_CAP_DENIED;
    bool redrawn = false, window = req->source == WIN_CAP_WINDOW;
    if (window) rmutex_lock(&lock);             /* read from the window's own buffer: no frame to wait for */
    else if (!capture_lock(&redrawn)) return WIN_CAP_BUSY;
    int r = capture_refused();
    struct win *w = NULL;
    struct display_rect src = { 0, 0, screen_w, screen_h };
    if (!r && req->source == WIN_CAP_RECT) {
        if (req->w <= 0 || req->h <= 0 || req->x < 0 || req->y < 0 || req->x > screen_w - req->w || req->y > screen_h - req->h)
            r = WIN_CAP_BAD;
        else src = (struct display_rect){ req->x, req->y, req->x + req->w, req->y + req->h };
    } else if (!r && req->source == WIN_CAP_WINDOW) {
        w = by_id(req->win);
        if (w && w->minimized && !capture_private(w, true)) r = WIN_CAP_BUSY;  /* nothing of it now: ask later */
        else if (!capturable(w)) r = WIN_CAP_NOWIN;
        else src = (struct display_rect){ 0, 0, geo(w).w, geo(w).h };
    }
    int sw = src.x1 - src.x0, sh = src.y1 - src.y0;
    if (!r) {
        if (out) *out = (struct win_capture_info){ sw, sh };
        if (dst_w != sw || dst_h != sh) r = WIN_CAP_SIZE;
    }
    if (!r && w) {
        /* The window's own pixels with its frame, drawn as the scene draws it: whole even where another window
         * covers it or the screen cuts it off. Nothing of the window is kept past the lock. */
        struct gfx_surface s;
        surf_set(&s, dst, sw, sh, ui_pct);
        s.stride = dst_pitch / 4;
        int px = mx, py = my;
        mx = my = -1;                                           /* no hover marks of the pointer */
        draw_alone(&s, w, true);
        mx = px; my = py;
    } else if (!r) {
        for (int y = 0; y < sh; y++)
            memcpy((uint8_t *)dst + (size_t)y * (size_t)dst_pitch, &scene.px[(src.y0 + y) * scene.stride + src.x0], (size_t)sw * 4);
        capture_bell(dst, dst_pitch, sw, sh, src.x0, src.y0);
        capture_shield(dst, dst_pitch, sw, sh, src.x0, src.y0, CAP_APP);
    }
    if (window) rmutex_unlock(&lock);
    else capture_unlock(redrawn);
    return r;
}

int win_capture_targets(struct win_capture_target *out, int max)
{
    if (!ready) return WIN_CAP_NODISPLAY;
    if (max < 0 || (!out && max)) return WIN_CAP_BAD;
    const struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
    if (!win_capture_allowed(me->uid)) return WIN_CAP_DENIED;
    rmutex_lock(&lock);
    int n = capture_refused();
    for (int i = 0; n >= 0 && i < norder && (n < max || !max); i++) {
        const struct win *w = by_id(order[i]);
        if (!capturable(w)) continue;
        if (!max) { n++; continue; }                    /* only how many there are */
        struct win_capture_target *t = &out[n++];
        memset(t, 0, sizeof(*t));
        const struct wgeo g = geo(w);
        t->id = w->id; t->x = g.x; t->y = g.y; t->w = g.w; t->h = g.h; t->z = i;
        if (w->owner == me->id && w->owner_serial == me->serial) t->flags |= WIN_CAPT_OWN;
        strlcpy(t->title, w->title, sizeof(t->title));
    }
    rmutex_unlock(&lock);
    return n;
}

#ifdef INPUT_INJECT_TEST
/* Test image only: bytes that are not zero in the event queues of the windows in use (*live) and of the free
 * window slots (*free_slots, must be 0: destroy() wipes) */
void win_test_queue_bytes(int *live, int *free_slots)
{
    *live = *free_slots = 0;
    rmutex_lock(&lock);
    for (struct win *w = wins_first; w; w = w->next)         /* a closed one still here counts as free */
        for (size_t k = 0; k < sizeof(w->evq.q); k++)
            if (((const uint8_t *)w->evq.q)[k]) (*(w->used ? live : free_slots))++;
    rmutex_unlock(&lock);
}
#endif

void gui_mem_stats(struct gui_mem *m)
{
    memset(m, 0, sizeof(*m));
    rmutex_lock(&lock);
    for_each_win(w) { m->windows++; m->window_bytes += (uint32_t)w->surf.w * (uint32_t)w->surf.h * 4; }
    rmutex_unlock(&lock);
    m->scene_bytes = m->fb_bytes = (uint32_t)(screen_w * screen_h * 4);
    m->wallpaper_bytes = 0;                                 /* no picture: the desktop is filled as it is drawn */
}

#ifdef C3_TESTS
/* What a click on the close button does, for the first window of a task; false when it has none (proc_test.c) */
bool win_test_close_click(int owner)
{
    bool found = false;
    rmutex_lock(&lock);
    for_each_win(w) if (!found && w->owner == owner) { request_close(w); found = true; }
    rmutex_unlock(&lock);
    return found;
}
#endif

#ifdef C3_TESTS
/* Lock in the server's own turn, right after its next frame: what follows is then within that frame's time
 * (tools/session-test.py) */
void win_test_lock_after_frame(void) { test_lock_after_frame = true; }
#endif

/* Window i (0..) from back to front, for guiperf and the test tools; false when there is none */
bool gui_win_info(int i, struct gui_win *out)
{
    bool ok = false;
    rmutex_lock(&lock);
    struct win *w = i >= 0 && i < norder ? by_id(order[i]) : NULL;
    if (w) {
        out->id = w->id; out->x = w->x; out->y = w->y; out->w = w->w; out->h = w->h; out->top = top_h(w);
        strlcpy(out->title, w->title, sizeof(out->title));
        out->minimized = w->minimized; out->maxed = w->maxed;
        out->btn_x = PX(w->x + UI_TB_X + UI_TB_DOT / 2); out->btn_step = PX(UI_TB_STEP); out->btn_y = PX(w->y + TITLE_H / 2);
        out->chip_x = out->chip_y = -1;
        dock_now(&dquery);
        int k = has_chip(w) ? dock_cell_of(&dquery, app_of(w)) : -1;
        if (k >= 0) {
            out->chip_x = PX(dquery.plan.cell[k].r.x + dquery.plan.cell[k].r.w / 2);
            out->chip_y = PX(dquery.plan.cell[k].r.y + dquery.plan.cell[k].r.h / 2);
        }
        ok = true;
    }
    rmutex_unlock(&lock);
    return ok;
}

#ifdef C3OS_TEST
/* Test hooks (TEST=1 builds only, see gui/test_hooks.c): geometry of what is on screen, for the automated GUI tests */
void win_test_redraw(void) { scene_dirty = true; gui_wake(); }

void win_test_dump(void)
{
    rmutex_lock(&lock);
    struct bar_layout b;
    bar_layout(&b);
    printf("screen w=%d h=%d bar=%d pointer=%d,%d scale=%d\n", screen_w, screen_h, PX(PANEL_H), rmx, rmy, ui_pct);
    printf("bar start=%d,%d power=%d,%d popup=%d bell=%d,%d snd=%d,%d wifi=%d,%d bt=%d,%d\n", PX(b.logo_x + CELL / 2), PX(PANEL_H / 2), PX(b.pwr_x + CELL / 2), PX(PANEL_H / 2),
           pop.kind, PX(b.bell_x + CELL / 2), PX(PANEL_H / 2), b.snd_x < 0 ? -1 : PX(b.snd_x + CELL / 2), PX(PANEL_H / 2),
           b.wifi_x < 0 ? -1 : PX(b.wifi_x + CELL / 2), PX(PANEL_H / 2),
           b.bt_x < 0 ? -1 : PX(b.bt_x + CELL / 2), PX(PANEL_H / 2));
    if (pop.kind == P_QUICK) {                          /* the power button of the quick controls has no label */
        struct pop_geo g;
        struct qitem q[QK_COUNT];
        popup_probe(&g);
        for (int i = 0, n = quick_layout(&g, q); i < n; i++)
            if (q[i].id == QK_POWER) printf("quick power=%d,%d\n", PX(q[i].x + q[i].w / 2), PX(q[i].y + q[i].h / 2));
    }
    for (int i = 0; i < b.nsigns; i++)
        printf("sign kind=%d at=%d,%d w=%d label=%s\n", b.sign[i].kind, PX(b.sign[i].x + b.sign[i].w / 2), PX(PANEL_H / 2),
               b.sign[i].w, privsign_label(b.sign[i].kind));
    for (int i = 0; i < b.nmenus; i++) printf("menu at=%d,%d title=%s\n", PX(b.menu[i].x + b.menu[i].w / 2), PX(PANEL_H / 2), b.menu[i].title);
    winswitch_test_dump();
    dock_now(&dquery);
    const struct dock_rect *box = &dquery.plan.box;
    printf("dock x=%d y=%d w=%d h=%d shown=%d\n", PX(box->x), PX(box->y), PX(box->w), PX(box->h), dock_shown());
    for (int i = 0; i < dquery.plan.ncells; i++) {
        const struct dock_cell *c = &dquery.plan.cell[i];
        if (c->kind != DOCK_APP) continue;
        struct win *oldest;
        int n = app_windows(dquery.app[c->app].id, &oldest);
        printf("chip id=%d at=%d,%d windows=%d app=%s\n", oldest ? oldest->id : -1, PX(c->r.x + c->r.w / 2), PX(c->r.y + c->r.h / 2), n,
               dquery.app[c->app].id);
    }
    if (b.rec_w) printf("recording at=%d,%d label=%s\n", PX(b.rec_x + b.rec_w / 2), PX(PANEL_H / 2), b.rec);
    for (int i = 0; i < norder; i++) {
        struct win *w = by_id(order[i]);
        if (!w) continue;
        int by = w->y + TITLE_H / 2, bx = w->x + UI_TB_X + UI_TB_DOT / 2;
        printf("win id=%d pid=%d x=%d y=%d w=%d h=%d top=%d z=%d focus=%d min=%d max=%d close=%d,%d minimize=%d,%d maximize=%d,%d title=%s\n",
               w->id, w->owner, PX(w->x), PX(w->y), PX(w->w), PX(w->h), PX(top_h(w)), i, w->id == focus_id, w->minimized, w->maxed,
               PX(bx), PX(by), PX(bx + UI_TB_STEP), PX(by), PX(bx + 2 * UI_TB_STEP), PX(by), w->title);
    }
    rmutex_unlock(&lock);
}
#endif

/* ---- for asking the apps before the session ends (ending.h) ---- */
/* A guest (the file chooser) belongs to the app it stands over: it is neither listed nor asked. It is one from
 * the start, not only once it has been put over that window: its program was started to stand there, which the
 * window records when it is made. A system app alone can start a program so (C3_spawn, over_win), so no app can
 * claim it for its own windows. */
static bool is_guest(const struct win *w) { return w->used && (w->guest || (w->helper_of && by_id(w->helper_of))); }
static bool end_counts(const struct win *w, int skip) { return w->used && !w->trusted && !is_guest(w) && w->owner != skip; }

bool gui_end_choosing(void)
{
    for_each_win(w) if (is_guest(w)) return true;
    return false;
}

/* Who a window belongs to, as the system knows it: by the app id the loader gave its program, never by the
 * title or the menu name, which the app chooses. A loose program is marked as such, so that it cannot pass
 * for an app of the system by its file name. */
static void app_identity(const struct win *w, struct end_app *a)
{
    const char *app = app_of(w);
    struct app_info info;
    app_info(app, w, &info);
    strlcpy(a->app, app, sizeof(a->app));
    strlcpy(a->name, info.name, sizeof(a->name));
    a->icon = info.icon;
}

int gui_end_apps(struct end_app *out, int max, int skip)
{
    int16_t at[MAX_TASKS];                  /* the place of each task in `out`, -1: not met yet */
    int n = 0;
    memset(at, 0xFF, sizeof(at));
    for_each_win(w) {
        if (!end_counts(w, skip) || !task_alive(w->owner, w->owner_serial)) continue;
        if (at[w->owner] < 0) {
            at[w->owner] = (int16_t)n++;
            if (at[w->owner] < max) {
                out[at[w->owner]] = (struct end_app){ .owner = w->owner, .serial = w->owner_serial };
                app_identity(w, &out[at[w->owner]]);
            }
        }
        int k = at[w->owner];
        if (k < max && !out[k].hold[0]) strlcpy(out[k].hold, w->hold, sizeof(out[k].hold));
    }
    return n;
}

void gui_end_ask(int reason, int skip)
{
    filepick_cancel_all();                  /* the panel that may follow is not to stand under a dialog */
    keyask_cancel_all();
    for_each_win(w)
        if (end_counts(w, skip) && !w->over) {                  /* a question is not dismissed by the system */
            w->asked = true;
            push_event(w, &(struct win_event){ .type = WIN_EV_CLOSE, .key = (uint32_t)reason });
        }
}

/* Only an app none of whose windows has been asked: a further window of an asked one may be its question */
void gui_end_ask_new(int reason)
{
    for_each_win(w) {
        if (!end_counts(w, -1) || w->over || w->asked) continue;
        bool known = false;
        for_each_win(o)
            if (o->asked && o->owner == w->owner && o->owner_serial == w->owner_serial) { known = true; break; }
        w->asked = true;
        if (!known) push_event(w, &(struct win_event){ .type = WIN_EV_CLOSE, .key = (uint32_t)reason });
    }
}

void gui_end_forget(void)
{
    for_each_win(w) { w->hold[0] = 0; w->asked = false; }
}

void gui_end_raise(const struct end_app *app)
{
    int top = -1;
    for (int i = 0; i < norder; i++) {                  /* the one of its windows that is in front */
        const struct win *w = by_id(order[i]);
        if (w && w->owner == app->owner && w->owner_serial == app->serial) top = w->id;
    }
    if (top >= 0) { raise(top); scene_dirty = true; }
}

void gui_damage(int x, int y, int w, int h) { damage(x, y, w, h); }

/* A text of an app as it may be shown: one line of printable characters, nothing that reorders the text, cut on a
 * character boundary to fit `cap` bytes with the final NUL */
void gui_clean_text(char *out, int cap, const char *text)
{
    int n = 0;
    const char *p = text ? text : "", *end = p + strlen(p);
    while (p < end) {
        uint32_t cp;
        int len = gfx_utf8_next(p, end, &cp);
        bool shown = cp >= 0x20 && !(cp >= 0x7F && cp <= 0x9F) && !(cp >= 0x200B && cp <= 0x200F) &&
                     !(cp >= 0x2028 && cp <= 0x202E) && !(cp >= 0x2066 && cp <= 0x2069) && cp != 0xFEFF && cp != 0xFFFD;
        if (shown) {
            if (n + len >= cap) break;
            memcpy(out + n, p, (size_t)len);
            n += len;
        }
        p += len;
    }
    out[n] = 0;
}

int win_hold_close(int id, const char *text)
{
    char clean[WIN_HOLD_MAX];
    gui_clean_text(clean, sizeof(clean), text);
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) strlcpy(w->hold, clean, sizeof(w->hold));
    unlock_and_wake();
    return w ? 0 : -1;
}

/* ---- for the session code (gui_session.h) ---- */
void gui_lock(void)   { rmutex_lock(&lock); }
bool gui_lock_within(uint32_t ms) { return rmutex_lock_timeout(&lock, ms); }
void gui_unlock(void) { unlock_and_wake(); }     /* the session, the dialogs, the end of a session */
void gui_redraw(void) { scene_dirty = true; gui_wake(); }

void gui_shield_changed(bool up)
{
    if (up) paste_end();                    /* no paste outlives a lock or a sign-out */
    if (up) winswitch_abort();              /* wiped before the lock screen is drawn */
    if (up) dnd_cancel();                   /* before the screen is locked for good */
    if (up) fullscreen_leave();
    struct win *g = by_id(grab_id), *f = by_id(focus_id);
    if (up && g) push_event(g, &(struct win_event){ .type = WIN_EV_MOUSE_UP, .button = 1 });
    if (up) middle_release();
    if (up) close_overlays();               /* quick search does not wait behind the lock screen */
    if (up) leave_others(NULL);             /* before the screen is locked for good: no events after this */
    if (f) push_event(f, &(struct win_event){ .type = WIN_EV_FOCUS, .down = !up });
    pop.kind = P_NONE;
    dpress.down = dk.revealed = false;
    clippop_close();
    drag_id = grab_id = rs.id = -1;
    held_code = -1;
    if (up) transition_end_all();
    scene_dirty = true;
}

/* WIN_EV_SESSION for every window: the screen was locked or unlocked. Marks no damage. */
void gui_session_event(int state)
{
    for_each_win(w) push_event(w, &(struct win_event){ .type = WIN_EV_SESSION, .key = (uint32_t)state, .mods = 0 });
}

#define MODAL_MUTE_MS 700
void gui_modal_closed(void) { muted_until = ticks + MODAL_MUTE_MS; held_code = -1; }

void gui_modal_opened(void)
{
    paste_end();                            /* no paste outlives a dialog of the system */
    winswitch_abort();
    fullscreen_leave();                     /* before the first frame of the prompt */
    dnd_cancel();
    struct win *g = by_id(grab_id);
    if (g) push_event(g, &(struct win_event){ .type = WIN_EV_MOUSE_UP, .button = 1 });
    middle_release();
    pop.kind = P_NONE;
    clippop_close();
    drag_id = grab_id = -1;
    held_code = -1;
    transition_end_all();
}

void gui_close_all(void)
{
    for_each_win(w) push_event(w, &(struct win_event){ .type = WIN_EV_CLOSE, .key = WIN_CLOSE_SIGN_OUT });
}

int gui_idle_inhibit(int id, bool on, int me)
{
    struct win *w = by_id(id);
    if (!w || w->trusted || w->minimized || w->closing) return -1;
    int owner = w->owner;
    bool mine = owner == me || (tasks[owner].parent == me && tasks[owner].parent_serial == tasks[me].serial);
    if (!mine) return -1;
    w->no_idle_lock = on;
    return 0;
}

bool gui_idle_inhibited(void)
{
    for_each_win(w) {
        if (w->no_idle_lock && !w->minimized && !w->closing && task_alive(w->owner, w->owner_serial)) return true;
    }
    return false;
}

int gui_window_count(void)
{
    return norder;
}

void gui_kill_owners(void)
{
    for_each_win(w) {
        if (w->owner == current_task->id || !task_alive(w->owner, w->owner_serial)) continue;
        /* an essential task (the permission prompt) cannot be ended: only its window goes */
        if (task_kill_serial(w->owner, w->owner_serial) == KILL_PROTECTED) destroy(w);
    }
}

/* At the end of a session: nothing the user copied stays behind */
void gui_clip_clear(void)
{
    rmutex_lock(&lock);
    clip_clear();
    cliph_clear();
    clippop_close();
    scene_dirty = true;
    unlock_and_wake();
}

/* Close the windows of tasks that have ended, and give back the memory of closed windows that nobody sleeps
 * on. Only the server loop calls this, when nothing walks the list. */
static void reap_dead(void)
{
    for_each_win(w) if (!task_alive(w->owner, w->owner_serial)) destroy(w);
    for (struct win *w = wins_first, *next; w; w = next) {
        next = w->next;
        if (w->used) continue;
        bool waited = false;
        for (int i = 0; i < WIN_MAX_WAITERS; i++) waited = waited || waiter_live(w, i);
        if (waited) continue;
        if (w->prev) w->prev->next = next;
        else wins_first = next;
        if (next) next->prev = w->prev;
        else wins_last = w->prev;
        win_px_free(w, sizeof(*w));
    }
    if (order != order_first && norder <= ORDER_FIRST / 2) {     /* few again: the pages go back */
        memcpy(order_first, order, (size_t)norder * sizeof(order[0]));
        win_px_free(order, (size_t)order_cap * sizeof(order[0]));
        order = order_first;
        order_cap = ORDER_FIRST;
    }
    px_unpark();
}

/* Frames follow the display's refresh, on a regular grid: the next one is one period after the time the last one
 * was due, so a frame a little late does not move the ones after it. After a pause (the screen did not change for
 * longer than a period) the first frame comes at once and starts a new grid. */
static uint64_t next_frame_after(uint64_t due, uint64_t now)
{
    uint64_t period = refresh_us();
    return now - due < period ? due + period : now + period;
}

static uint32_t sooner(uint32_t ms, uint64_t at_us, uint64_t now_us)
{
    uint32_t left = at_us > now_us ? (uint32_t)((at_us - now_us + 999) / 1000) : 1;
    return left < ms ? left : ms;
}

/* How long the loop may sleep when nothing wakes it: until the next thing it has to do by itself. Every timer of
 * the loop has its line here. Call with the lock held. */
static uint64_t loop_wait(uint64_t next_frame, bool input_irq, bool shield)
{
    uint64_t now = platform_time_us();
    /* the next second: the clock and the figures in the bar, the lock and login screens, the idle lock, the
     * countdowns of the dialogs, what expires (launches, clipboard secrets, grants), tasks that died unnoticed */
    uint32_t ms = sooner(UINT32_MAX, (now / 1000000 + 1) * 1000000, now);
    if (!input_irq && ms > POLL_MS) ms = POLL_MS;
    if (held_code >= 0) {                                               /* auto-repeat */
        uint64_t a = held_since + repeat_delay_us, b = held_last + repeat_period_us, at = a > b ? a : b;
        ms = sooner(ms, at >= now ? at + 1000 : now + POLL_MS * 1000, now); /* past due: the app is behind */
    }
    bool frame = ndmg || scene_dirty || present_waiting || winanim_active() || winswitch_wants_panel(now_ms()) ||
                 (push.app[0] && !shield);
    for_each_win(w) {
        if (w->stand) {                                                 /* a resized window is waited for */
            int32_t left = (int32_t)(w->stand_until - millis());
            if (left <= 0) frame = true;
            else if ((uint32_t)left < ms) ms = (uint32_t)left;
        }
        if (!shield && (w->theme_owed || w->list_owed)) ms = sooner(ms, now + 50000, now);   /* its queue is full */
        if (w->flip_due) frame = true;                                  /* a swap waits for the next frame */
        if (fr_pending(&w->fr) && ms > POLL_MS) ms = POLL_MS;           /* a request has time limits of its own */
    }
    if (owes && ms > POLL_MS) ms = POLL_MS;                             /* the screen was being read */
    if (theme_known && (dark != theme_dark || accent != theme_accent)) ms = 1;    /* seen by the last frame */
    if (rs.id >= 0) ms = sooner(ms, now + FRAME_US, now);               /* a resize drag */
    if (scroller.coasting) ms = sooner(ms, now + FRAME_US, now);        /* a trackpad's momentum */
    uint32_t t = millis(), c = cursor_next_ms(pointer_shape(), t);       /* a pointer that moves by itself */
    if (c < ms) ms = c;
    c = dnd_pointer_wait_ms(t);                                      /* a silent drag target */
    if (c < ms) ms = c;
    if (launching.pid && t - launching.at < LAUNCH_SHOW_MS && LAUNCH_SHOW_MS - (t - launching.at) < ms)
        ms = LAUNCH_SHOW_MS - (t - launching.at);
    if (hint_on && (int32_t)(hint_until - t) < (int32_t)ms) ms = (int32_t)(hint_until - t) > 0 ? hint_until - t : 1;
    if (pointer_hidden && t - real_move_ms < FS_GRACE_MS && FS_GRACE_MS - (t - real_move_ms) < ms)
        ms = FS_GRACE_MS - (t - real_move_ms);
    if (ending_pending()) ms = sooner(ms, now + 50000, now);            /* apps are closing */
    uint32_t sw = winswitch_wait_ms(now_ms());                          /* the switcher's delay, its pictures */
    if (sw < ms) ms = sw;
    if (layered && shrink_since) ms = sooner(ms, shrink_since + SHRINK_US, now);
    uint32_t n = notify_next_ms(millis()), p = privacy_next_ms();
    if (n < ms) ms = n;
    if (p < ms) ms = p;
    uint64_t until = now + (ms ? ms : 1) * 1000ull;
    return frame && next_frame < until ? (next_frame > now ? next_frame : now) : until;
}

/* ---- the interface size (docs/graphics/ui-scale.md) ---- */

/* The screen at 'percent': the logical size, the scene, the pointer and what draws by itself */
static void size_set(int percent)
{
    ui_pct = percent;
    log_w = winscale_logical(screen_w, percent);
    log_h = winscale_logical(screen_h, percent);
    gfx_set_scale(&scene, percent);
    cursor_set_scale(percent);
    splash_set_scale(percent);
}

/* Put another size into effect, its atlases unpacked already. Every window that draws at the size gets a buffer of
 * the new one, holding what it showed stretched; one that cannot be had keeps its old buffer, which is shown
 * stretched until a later change. Lock held. */
static void size_change(int percent)
{
    /* what is going on with the pointer or the keyboard ends: its places are of the old size */
    winswitch_abort();
    dnd_cancel();
    transition_end_all();
    pop.kind = P_NONE;
    dk.revealed = dpress.down = false;
    clippop_close();
    drag_id = grab_id = mid_id = rs.id = -1;
    grab_left = false;
    held_code = -1;
    layers_end();
    size_set(percent);
    int x = rmx, y = rmy;
    rmx = -1;
    pointer_set(x, y);
    cur_x = cur_y = -100;
    nov = 0;
    owes = false;
    memset(&shown_history, 0, sizeof(shown_history));
    for_each_win(w) {
        thumb_drop(w);
        int cw = w->w, ch = w->h, th = top_h(w);
        if (w->full || w->flags & (WIN_F_COVER | WIN_F_BOTTOM)) { cw = GUI_W; ch = GUI_H; }
        else if (w->maxed) {
            struct display_rect a = work_area(true);
            w->x = a.x0; w->y = a.y0;
            cw = a.x1 - a.x0; ch = a.y1 - a.y0 - th;
        } else if (w->resizable) {                  /* one that no longer fits gets smaller */
            struct display_rect a = work_area(false);
            if (cw > a.x1 - a.x0) cw = a.x1 - a.x0 > w->min_w ? a.x1 - a.x0 : w->min_w;
            if (ch > a.y1 - a.y0 - th) ch = a.y1 - a.y0 - th > w->min_h ? a.y1 - a.y0 - th : w->min_h;
        }
        bool sized = cw != w->w || ch != w->h;
        if ((sized || w->surf.w != gfx_px(cw, winscale_of_window(w->flags, percent)) ||
             w->surf.h != gfx_px(ch, winscale_of_window(w->flags, percent))) && !resize_client(w, cw, ch) && w->maxed)
            w->restore_due = true;                  /* no memory for the maximised size: tried again */
        if (!w->maxed && !w->full && !(w->flags & (WIN_F_COVER | WIN_F_BOTTOM))) {
            if (w->flags & WIN_F_FRAMELESS) clamp_pos(w);
            else keep_reachable(w);
        }
        if (w->flags & WIN_F_REAL_PIXELS)
            push_event(w, &(struct win_event){ .type = WIN_EV_SCALE, .key = (uint32_t)percent, .x = w->w, .y = w->h });
    }
    syspage_tick();             /* programs that hear of it read the new logical screen */
    scene_dirty = true;
}

/* The setting ui.scale may have changed. A size that would leave less than 800 x 600 logical, or whose atlases
 * cannot be unpacked, is not applied. Called with the lock held; it is let go while the atlases are unpacked,
 * which may sleep. */
static void size_follow(void)
{
    int want = winscale_effective(setting_get_int("ui.scale", 100), screen_w, screen_h, ui_pct);
    if (want == ui_pct) return;
    rmutex_unlock(&lock);
    bool ok = atlas_use(want);
    rmutex_lock(&lock);
    if (ok) size_change(want);
}

/* A service (SERVICE() of include/c3os.h) with twice the usual stack: the menus and the dock keep their rows on
 * it, several deep when a row starts an app. */
#define GUI_STACK 16384
APP_DEFINE(gui, "", "display server (compositor)", CMD_ROOT | CMD_SERVICE, GUI_STACK)
{
    /* Above every program, as the other system services: a frame is never late because programs compute */
    irq_state_t pf = arch_irq_save();
    current_task->prio = PRIO_MAX;
    arch_irq_restore(pf);
    /* The screen comes through include/display.h; its size is whatever the display has */
    disp = splash_display();                /* with the boot screen on it, which stays until the first frame */
    if (!disp) {
        kprintf("[gui] no display (in QEMU start with -device virtio-gpu-pci or ramfb): GUI disabled\n");
        for (;;) task_sleep(3600000);
    }
    screen_w = disp->mode.width; screen_h = disp->mode.height;
    log_w = screen_w; log_h = screen_h;
    hw_cursor = hw_cursor_init();
    under_fit(0);
    int ndev = vinput_init();
    uint32_t *sp = screen_alloc((size_t)screen_w * screen_h * 4);
    if (!sp) { kprintf("[gui] out of memory\n"); for (;;) task_sleep(3600000); }
    gfx_surface_init(&scene, sp, screen_w, screen_h, screen_w);
    gfx_count_surf = &scene;
    /* the size is unpacked before anything is drawn at it or told about it */
    const int boot_pct = winscale_effective(setting_get_int("ui.scale", 100), screen_w, screen_h, 100);
    size_set(atlas_use(boot_pct) ? boot_pct : 100);
    rmx = screen_w / 2; rmy = screen_h / 2;
    mx = UNPX(rmx); my = UNPX(rmy);
    server_id = current_task->id;
    server_serial = current_task->serial;
    splash_step(SPLASH_DISPLAY_SERVER);
    dock_settings_load();
    trash_count_start();
    session_init();                         /* boot ends at the login screen */
    sem_init(&wake_sem, 0);
    ready = true;
    vinput_set_notify(gui_wake);
    bool input_irq = vinput_irq_driven();   /* false: some device has to be read on a timer */
    kprintf("[gui] %dx%d display, %d input device(s), %s%s\n", screen_w, screen_h, ndev, disp->name,
            hw_cursor ? " with hardware cursor" : "");
    app_background();
    uint32_t last_clock = 0, seen_settings = 0;
    uint64_t next_frame = 0;                /* when the next frame is due (platform_time_us) */
    bool app_pixels = false;                                        /* the next frame shows something an app presented */
    if (platform_screen_wait) platform_screen_wait();
    for (;;) {
        while (sem_take(&wake_sem, 0)) { }
        irq_state_t wf = arch_irq_save();
        wake_posted = false;                                        /* before looking: what comes later wakes again */
        arch_irq_restore(wf);
#ifdef C3_TESTS
        test_turns++;
#endif
        guiperf_wakeup();
        rmutex_lock(&lock);
        struct vinput_event e;
        int budget = INPUT_BUDGET;
        while (budget > 0 && vinput_poll(&e)) { budget--; trace_event(TR_INPUT, e.type, e.code); handle(&e); }
        crypto_wipe(&e, sizeof(e));                                 /* the last key code does not stay on this stack */
        if (budget == 0) istat.budget_out++;
        inject_drain();
        if (held_code >= 0 && repeat_on) {                          /* auto-repeat */
            uint64_t now = platform_time_us();
            struct win *fw = by_id(focus_id);
            /* no repeat while the app still has events to work through: a slow app must not keep
             * "typing" after the key is released */
            if (now - held_since > repeat_delay_us && now - held_last > repeat_period_us && !(fw && !evq_empty(&fw->evq))) { held_last = now; if (key_event(held_code, true)) held_code = -1; }
        }
        reap_dead();
        if (media_tick()) scene_dirty = true;                       /* what plays changed, or its app ended */
        if (sound_gui_tick()) scene_dirty = true;                   /* the volume, or what is plugged in */
        if (wifi_gui_tick(pop.kind == P_WIFI)) scene_dirty = true;  /* the networks, the signal, the switch */
        if (bt_gui_tick()) scene_dirty = true;                      /* the adapter, or a device came or went */
        if (battery_gui_tick()) scene_dirty = true;                 /* the charge, the cable */
        if (clippop_up() && clip_popup_barred()) { clippop_close(); scene_dirty = true; }
        if (scroller.coasting) {
            int px = trackpad_coast(&scroller, platform_time_us());
            scroll_deliver(trackpad_lines(&scroller, px), px);
        }
        leave_check();
        ending_tick();
        theme_flush();
        update_cpu();
        uint32_t sv = settings_version();
        if (sv != seen_settings) {
            seen_settings = sv;
            scene_dirty = true;
            pointer_settings_load();
            keyboard_settings_load();
            dock_settings_load();
            size_follow();
            for_each_win(w) if (w->maxed) fit_maximized(w); /* the dock may take another strip of the screen */
        }
        uint32_t sec = (uint32_t)(platform_time_us() / 1000000u);
        /* While the login or lock screen is up it is the only thing drawn, as a whole and only when it
         * asked for it (gui_redraw, session_tick): what apps present behind it is not shown, and the
         * desktop is composed afresh when the shield goes (gui_shield_changed). */
        bool shield = session_shield();
        if (sec != last_clock) {                                    /* clock, CPU and memory figures */
            instances_expire();
            last_clock = sec;
            if (!shield) { if (full_id < 0) damage(0, 0, GUI_W, PANEL_H); }
            else if (session_tick()) scene_dirty = true;
            if (!shield && session_idle_tick) session_idle_tick();
            if (!shield && admin_tick()) scene_dirty = true;
            static int trash_seen;
            if (trash_count_items() != trash_seen) { trash_seen = trash_count_items(); scene_dirty = true; }
            clip_expire();                          /* a secret past its time is wiped even if nobody reads */
            dnd_tick(millis());
            handoff_tick();
            filepick_tick();
            keyask_tick();
        }
        if (privsign_update()) {                                    /* camera, microphone, screen: the signs */
            if (shield || pop.kind == P_PRIVACY) scene_dirty = true;    /* the popup lists the apps, live */
            else if (full_id < 0) damage(0, 0, GUI_W, PANEL_H);
            else damage(GUI_W - SIGNS_ROOM_W, 0, SIGNS_ROOM_W, PANEL_H);
        }
        if (rs.id >= 0) {                                           /* a size that waited for the app */
            struct win *rw = by_id(rs.id);
            if (rw && can_resize(rw)) resize_apply(rw, false);
        }
        /* While the composer has a frame it reads its buffer: nothing is drawn, so nothing is written there.
         * Damage waits; a secure screen drops the frame and does not. The hardware pointer moves on. */
        if (composer_show) composer_show();                     /* a composed frame the kernel has to copy */
        frames_tick();
        if (composer_busy && composer_busy()) {
            struct display_rect none[4];
            if (hw_cursor && cursor_stale()) pointer_areas(none, 0);
            rmutex_unlock(&lock);
            sem_take(&wake_sem, 1);
            continue;
        }
        if (layered && shrink_since && platform_time_us() - shrink_since >= SHRINK_US) scene_dirty = true;
        /* what apps present is taken when a frame is due: what comes until then costs nothing and is one frame */
        bool due = platform_time_us() >= next_frame;
        if (due) {
            present_waiting = false;
            if (collect_presents()) app_pixels = true;
        }
        if (due && winanim_active()) transition_frame(platform_time_us());  /* one step per frame */
        if (due && !shield) push_frame(platform_time_us());
        fullscreen_tick();
        if (winswitch_tick(now_ms())) switcher_damage();
        windows_flush(scene_dirty || ndmg);                         /* before the frame takes the damage */
        if (shield && !scene_dirty) ndmg = 0;
        /* A redraw of everything stays asked for until a frame can take it. Turned into damage any earlier, a
         * screen locked meanwhile (also by the idle lock, after 'shield' was read) would lose it above and keep
         * the desktop. */
        if (scene_dirty && due) { scene_dirty = false; ndmg = 0; damage(0, 0, GUI_W, GUI_H); }
        bool note = notify_tick(millis());
        if (note_hover) { note_hover = false; note = true; }
        if (shield || gui_trusted_prompt_showing()) note = false;   /* no toast over the shield or a prompt */
        uint64_t t0 = platform_time_us();
        if ((ndmg || winswitch_wants_panel(now_ms())) && due) {
            next_frame = next_frame_after(next_frame, t0);
            uint64_t px0 = gfx_count_px;
            shown_via = VIA_NONE;
            trace_event(TR_COMPOSE, 1, 0);
            uint32_t area = compose(note);
            trace_event(TR_COMPOSE, 0, area);
            frames_sent();
#ifdef C3_TESTS
            if (test_lock_after_frame) { test_lock_after_frame = false; session_lock(); }
#endif
            guiperf_frame(t0, (uint32_t)(platform_time_us() - t0), area, (uint32_t)(gfx_count_px - px0), area);
            if (app_pixels) { app_pixels = false; guiperf_shown(platform_time_us()); }
#ifdef INPUT_LATENCY
            if (lat.state >= 2 && lat.npres) {                          /* typing latency probe: this frame shows the app's drawing */
                lat.c_end = platform_time_us();
                lat.c_start = t0;
                lat.ncomp++;
                if (lat.state == 3) lat_finish();
            }
#endif
        } else if (owes && !scene_dirty) {                             /* the screen was being read */
            struct display_rect out[2 * NOTIFY_OVERLAY_RECTS + 5];      /* what else changed goes with it */
            out[0] = owed;
            int n = note ? overlay_areas(out, 1) : 1;
            shown_via = VIA_NONE;
            show(out, pointer_areas(out, n));
            /* only the old remainder went out: with damage still to be composed, a request collected since may be
             * about that, and the frame that draws it answers */
            if (!ndmg) frames_sent();
        } else if (!ndmg && due && frames_unchanged()) {
            next_frame = next_frame_after(next_frame, t0);
        } else if (scene_shown && !scene_dirty && (note || cursor_stale())) {    /* only the layers changed */
            struct display_rect out[2 * NOTIFY_OVERLAY_RECTS + 4];
            int n = note ? overlay_areas(out, 0) : 0;
            show(out, pointer_areas(out, n));
        }
        uint64_t until = budget == 0 ? platform_time_us() + 1000 : loop_wait(next_frame, input_irq, shield);
        rmutex_unlock(&lock);                                       /* budget 0: more input waits */
        sem_wait_until(&wake_sem, until);
    }
    return 0;                               /* not reached */
}

/* The next queued event of a window without waiting (the system call layer drains the queue with it) */
int win_pending(int id)
{
    int r = -1;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (w) {
        poll_watch(w);                          /* watch first, then look */
        r = has_event(w);
    }
    rmutex_unlock(&lock);
    return r;
}

int win_poll(int id, struct win_event *ev)
{
    int r = 0;
    rmutex_lock(&lock);
    struct win *w = by_id(id);
    if (!w) r = -1;
    else if (next_event(w, ev)) r = 1;
    rmutex_unlock(&lock);
    return r;
}

APP(inputstat, "", "input counters: events read, queue overflows, drops")
{
    struct vinput_stats v;
    vinput_stats(&v);
    printf("device    events  starved  max-backlog   (%u buffers each, %u interrupts)\n", (unsigned)v.buffers, (unsigned)v.irqs);
    printf("keyboard %7u %8u %12u\n", (unsigned)v.events[0], (unsigned)v.starved[0], (unsigned)v.max_backlog[0]);
    printf("pointer  %7u %8u %12u\n", (unsigned)v.events[1], (unsigned)v.starved[1], (unsigned)v.max_backlog[1]);
    printf("driver ring: max depth %u, moves merged %u, presses dropped %u, releases lost %u, late positions %u\n",
           (unsigned)v.ring_max_depth, (unsigned)v.merged_moves, (unsigned)v.dropped_presses, (unsigned)v.lost_releases, (unsigned)v.late_positions);
    printf("window queues (%d each, %d kept for keys and buttons): max depth %u, moves merged %u, moves dropped %u, moves evicted %u, events lost %u\n",
           EVQ_SIZE, EVQ_RESERVE, (unsigned)istat.max_depth, (unsigned)istat.merged, (unsigned)istat.dropped_moves, (unsigned)istat.evicted_moves, (unsigned)istat.lost);
    printf("keys with no focused window %u, poll budget used up %u\n", (unsigned)istat.key_nofocus, (unsigned)istat.budget_out);
    return 0;
}
