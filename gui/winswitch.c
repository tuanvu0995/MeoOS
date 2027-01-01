/* The window switcher's behaviour (winswitch.h). The order is by last use: windows are compared by the key
 * (used, id), so no list is kept here. The selection is an id until the panel exists and the panel's own after
 * that. */
#include "winswitch.h"
#include "c3os.h"
#include "hal.h"
#include "win.h"
#include "page.h"

enum { CODE_ESC = 1, CODE_TAB = 15, CODE_ENTER = 28, CODE_KP_ENTER = 96, CODE_UP = 103, CODE_LEFT = 105,
       CODE_RIGHT = 106, CODE_DOWN = 108 };

static struct {
    bool active;
    bool no_panel;              /* there was no memory for it */
    bool injected;              /* opened by injected input, whose modifiers are apart from the keyboard's */
    unsigned chord;             /* the modifiers that hold it open */
    int sel;                    /* without a panel: the chosen window, -1: none */
    int newest;                 /* ids above this were opened later and are not listed */
    uint32_t open_at;           /* when the panel is due */
    struct switcher *sw;        /* NULL until then */
} st;

static bool listed_now(int id, struct winswitch_window *w) { return id <= st.newest && winswitch_host_window(id, w); }

/* The window after `id` in the order of last use (SWITCHER_NEXT) or before it, wrapping at the ends. With
 * id -1, or an unknown one: the most (NEXT) or least recently used. -1: there is none. */
static int mru_step(int id, enum switcher_step step)
{
    struct winswitch_window from, w;
    bool known = id >= 0 && listed_now(id, &from), next = step == SWITCHER_NEXT;
    int best = -1, wrap = -1;
    uint64_t best_used = 0, wrap_used = 0;
    for (int i = winswitch_host_walk(0); i; i = winswitch_host_walk(i)) {
        if (!listed_now(i, &w)) continue;
        /* wrap: the first from the end the direction starts at; best: the nearest one beyond `id` */
        bool wraps = wrap < 0 || (next ? w.used > wrap_used || (w.used == wrap_used && i > wrap)
                                       : w.used < wrap_used || (w.used == wrap_used && i < wrap));
        if (wraps) { wrap = i; wrap_used = w.used; }
        if (!known) continue;
        bool beyond = next ? w.used < from.used || (w.used == from.used && i < id)
                           : w.used > from.used || (w.used == from.used && i > id);
        if (!beyond) continue;
        bool nearer = best < 0 || (next ? w.used > best_used || (w.used == best_used && i > best)
                                        : w.used < best_used || (w.used == best_used && i < best));
        if (nearer) { best = i; best_used = w.used; }
    }
    return best >= 0 ? best : wrap;
}

static void close_switcher(void)
{
    bool drawn = st.sw != NULL;
    switcher_close(st.sw);                  /* wipes the pictures, titles and backdrop */
    st.sw = NULL;
    st.active = false;
    winswitch_host_closed(drawn);
}

static void commit(void)
{
    int id = st.sw ? switcher_selected_id(st.sw) : st.sel;
    close_switcher();                       /* first: the window may then move from the dock */
    if (id >= 0) winswitch_host_activate(id);
}

void winswitch_abort(void)
{
    if (st.active) close_switcher();
}

void winswitch_start(enum switcher_step step, unsigned mods, bool injected)
{
    if (st.active || winswitch_host_barred() || winswitch_host_busy()) return;
    st.newest = 0;
    struct winswitch_window w;
    for (int i = winswitch_host_walk(0); i; i = winswitch_host_walk(i))
        if (i > st.newest && winswitch_host_window(i, &w)) st.newest = i;
    if (!st.newest) return;
    st.sel = mru_step(winswitch_host_current(), step);
    st.chord = !mods ? 0 : mods & WIN_MOD_LEADER ? WIN_MOD_LEADER : WIN_MOD_CTRL | WIN_MOD_ALT;
    st.injected = injected;
    st.no_panel = false;
    st.open_at = (uint32_t)(platform_time_us() / 1000) + WINSWITCH_DELAY_MS;
    st.active = true;
}

bool winswitch_active(void) { return st.active; }
bool winswitch_panel(void) { return st.sw != NULL; }

static void step_by(enum switcher_step step)
{
    if (st.sw) switcher_step(st.sw, step);
    else if (step == SWITCHER_NEXT || step == SWITCHER_PREV) st.sel = mru_step(st.sel, step);
}

bool winswitch_key(int code, bool down, unsigned mods)
{
    if (!st.active || !down) return true;
    switch (code) {
    case CODE_TAB:   step_by(mods & WIN_MOD_SHIFT ? SWITCHER_PREV : SWITCHER_NEXT); return false;
    case CODE_RIGHT: step_by(SWITCHER_NEXT); break;
    case CODE_LEFT:  step_by(SWITCHER_PREV); break;
    case CODE_UP:    step_by(SWITCHER_UP); break;
    case CODE_DOWN:  step_by(SWITCHER_DOWN); break;
    case CODE_ENTER: case CODE_KP_ENTER: commit(); return true;
    case CODE_ESC:   close_switcher(); return true;
    default:         return true;
    }
    if (!st.sw) st.open_at = (uint32_t)(platform_time_us() / 1000);     /* an arrow asks to see the panel */
    return false;
}

void winswitch_mods(unsigned mods, bool injected)
{
    if (st.active && injected == st.injected && (mods & st.chord) != st.chord) commit();
}

void winswitch_click(int x, int y)
{
    int id = st.sw ? switcher_hit(st.sw, x, y) : -1;
    if (id < 0) return;
    switcher_select(st.sw, id);
    commit();
}

void winswitch_wheel(int lines)
{
    if (st.sw && lines) switcher_wheel(st.sw, lines > 0 ? -1 : 1);
}

void winswitch_window_gone(int id)
{
    if (!st.active) return;
    if (st.sw) {
        switcher_remove(st.sw, id);
        if (!switcher_count(st.sw)) close_switcher();
    } else if (st.sel == id) {
        int next = mru_step(id, SWITCHER_NEXT);
        st.sel = next == id ? -1 : next;
    }
}

/* ---- the panel ---- */
static void *panel_alloc(size_t bytes, void *arg)
{
    (void)arg;
    return page_spare() ? screen_alloc(bytes) : NULL;
}

static void panel_free(void *p, size_t bytes, void *arg)
{
    (void)arg;
    screen_free(p, bytes);
}

static void make_thumb(int id)
{
    struct winswitch_window w;
    bool shown = listed_now(id, &w) && !w.private_window;
    switcher_put_thumb(st.sw, id, shown ? w.pixels : NULL, shown ? w.stride : 0, shown ? w.w : 0, shown ? w.h : 0);
}

bool winswitch_wants_panel(uint32_t now_ms)
{
    return st.active && !st.sw && !st.no_panel && (int32_t)(now_ms - st.open_at) >= 0;
}

void winswitch_build(const struct gfx_surface *scene)
{
    struct winswitch_window w;
    int count = 0;
    for (int i = winswitch_host_walk(0); i; i = winswitch_host_walk(i)) count += listed_now(i, &w);
    const struct switcher_env env = { .screen_w = scene->w, .screen_h = scene->h, .percent = scene->scale,
                                      .alloc = panel_alloc, .free = panel_free };
    st.sw = switcher_open(&env, count);
    if (!st.sw) {
        st.no_panel = true;
        winswitch_host_closed(true);            /* the scene holds the flat fills: draw it anew */
        return;
    }
    for (int i = 0, id = mru_step(-1, SWITCHER_NEXT); i < count; i++, id = mru_step(id, SWITCHER_NEXT)) {
        if (!listed_now(id, &w)) break;
        switcher_set_item(st.sw, i, &(struct switcher_item){ .id = id, .title = w.title, .app = w.app,
                                                             .icon = w.icon, .private_window = w.private_window });
    }
    switcher_select(st.sw, st.sel);
    switcher_blur(st.sw, scene);
    for (int id; (id = switcher_next_wanted(st.sw, true)) >= 0; ) make_thumb(id);
}

bool winswitch_tick(uint32_t now_ms)
{
    if (!st.active) return false;
    if (winswitch_host_barred()) { close_switcher(); return false; }
    if (!st.sw) return winswitch_wants_panel(now_ms);
    for (int i = 0, id; i < SWITCHER_THUMBS_PER_FRAME && (id = switcher_next_wanted(st.sw, false)) >= 0; i++)
        make_thumb(id);
    return true;
}

uint32_t winswitch_wait_ms(uint32_t now_ms)
{
    if (!st.active) return UINT32_MAX;
    if (st.sw) return switcher_next_wanted(st.sw, false) >= 0 ? 16 : UINT32_MAX;
    if (st.no_panel) return UINT32_MAX;
    int32_t left = (int32_t)(st.open_at - now_ms);
    return left > 0 ? (uint32_t)left : 1;
}

void winswitch_draw(struct gfx_surface *scene, const struct switcher_rect *clip, bool dark)
{
    if (st.sw) switcher_draw(st.sw, scene, clip, dark);
}

int winswitch_dirty(struct switcher_rect out[SWITCHER_DIRTY_MAX])
{
    return st.sw ? switcher_take_dirty(st.sw, out) : 0;
}

#ifdef C3OS_TEST
void winswitch_test_dump(void)
{
    printf("switcher active=%d panel=%d selected=%d count=%d\n", st.active, st.sw != NULL,
           !st.active ? -1 : st.sw ? switcher_selected_id(st.sw) : st.sel, st.sw ? switcher_count(st.sw) : 0);
    if (!st.sw) return;
    struct switcher_rect r = switcher_panel(st.sw), c;
    printf("switcher box=%d,%d,%d,%d\n", r.x, r.y, r.w, r.h);
    for (int i = winswitch_host_walk(0); i; i = winswitch_host_walk(i)) {
        if (!switcher_cell(st.sw, i, &c)) continue;
        int tw = 0, th = 0;
        bool thumb = switcher_thumb_size(st.sw, i, &tw, &th);
        printf("cell id=%d at=%d,%d thumb=%d size=%dx%d\n", i, c.x + c.w / 2, c.y + c.h / 2, thumb, tw, th);
    }
}
#endif
