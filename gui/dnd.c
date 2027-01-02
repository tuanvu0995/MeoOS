/* dnd.c - drag and drop inside the display server: the one drag, its data, the token of the last drop and the
 * plate beside the pointer (include/win.h, "Drag and drop"; gui/dnd.h for the boundary to compositor.c;
 * docs/graphics/gui.md, "Drag and drop").
 *
 * All state is guarded by the display server's lock. Nothing here waits for an app: a window that has not
 * answered refuses. The data of a drag lies in whole pages, at most WIN_DRAG_DATA_MAX bytes, and is freed on every
 * ending: cancel, a release nothing takes, and the end of the token (taken, a new drag, TOKEN_MS, its window). */
#include "dnd.h"
#include "gui_session.h"
#include "c3os_syscall.h"
#include "kernel.h"
#include "pathbuf.h"
#include "proc.h"
#include "uitheme.h"
#include "vfs.h"

void *win_px_alloc(size_t bytes);           /* whole pages (proc/sys_c3.c) */
void  win_px_free(void *px, size_t bytes);

#define TOKEN_MS      10000u                /* a drop that is not taken in this time is forgotten */
#define ANSWER_WAIT_MS 100u                 /* a window that stays silent this long refuses, for the pointer */

/* the plate: [pad icon gap label gap word pad] in a border of the accent, placed below and right of the pointer's
 * tip; the label in the body face, the word after it small and dim */
#define PLATE_H       22
#define PLATE_PAD     6
#define PLATE_GAP     6
#define PLATE_DX      16
#define PLATE_DY      10
#define LABEL_W_MAX   220

static struct {
    bool active, injected;
    bool moved;                             /* the pointer has been over a window */
    int source;                             /* window */
    struct dnd_source from;
    uint32_t serial;                        /* of this drag: ch of WIN_EV_DRAG */
    uint32_t kind, ops, count, bytes;
    uint8_t *data;
    char label[WIN_DRAG_LABEL_MAX];
    uint32_t icon[WIN_DRAG_ICON_SIDE * WIN_DRAG_ICON_SIDE];
    bool has_icon;
    unsigned button;
    int target;                             /* window that gets WIN_EV_DRAG, 0: none */
    bool answered, held;                    /* held: "not allowed" was shown when `target` was entered */
    uint32_t asked;                         /* when `target` was entered, ms */
    int op, word;                           /* the answer of `target` */
    int x, y;                               /* what the target was last told */
    unsigned mods;
    struct display_rect plate;              /* where the plate was last seen, for damage when it changes */
} d;

/* The data of the last drop, until the target takes it */
static struct {
    uint32_t id;                            /* 0: none */
    int window, owner;
    uint32_t owner_serial, kind, count, bytes, expires;
    struct dnd_source from;
    bool sandboxed;
    uint8_t *data;
    uint8_t opened[DND_OPEN_MAX / 8];       /* one descriptor for each item */
} tok;

static uint32_t next_serial, next_token;

__attribute__((weak)) bool dnd_offer_ok(const char *paths, uint32_t bytes, uint32_t ops, struct dnd_source *from)
{
    (void)paths; (void)bytes; (void)ops; (void)from;
    return false;
}

__attribute__((weak)) int dnd_file_open(const struct dnd_source *source, const char *path)
{
    (void)source; (void)path;
    return -C3_EPERM;
}

bool dnd_active(void) { return d.active; }
unsigned dnd_button(void) { return d.active ? d.button : 0; }
int dnd_answered_op(void) { return d.active && d.target && d.answered ? d.op : -1; }

bool dnd_pointer_refuses(uint32_t now_ms)
{
    if (!d.target) return true;
    if (d.answered) return d.op <= 0;
    return d.held || now_ms - d.asked >= ANSWER_WAIT_MS;
}

uint32_t dnd_pointer_wait_ms(uint32_t now_ms)
{
    if (!d.active || dnd_pointer_refuses(now_ms) || d.answered) return UINT32_MAX;
    return ANSWER_WAIT_MS - (now_ms - d.asked);
}

static void token_drop(void)
{
    if (!tok.id) return;
    win_px_free(tok.data, tok.bytes);
    memset(&tok, 0, sizeof(tok));
}

/* ---- the plate ---- */

static const char *word_text(int word)
{
    static const char *const text[] = { "", "Move", "Copy", "Open", "Paste", "Pin", "Unpin" };
    return word > WIN_DRAG_WORD_NONE && word <= WIN_DRAG_WORD_UNPIN ? text[word] : "";
}

/* The label, cut to LABEL_W_MAX pixels on a character boundary */
static int label_bytes(void)
{
    const char *p = d.label, *end = p + strlen(p);
    while (p < end) {
        uint32_t cp;
        int len = gfx_utf8_next(p, end, &cp);
        if (gfx_text_width_n(GFX_BODY, d.label, (int)(p - d.label) + len) > LABEL_W_MAX) break;
        p += len;
    }
    return (int)(p - d.label);
}

static int plate_width(void)
{
    int w = 2 * PLATE_PAD + (d.has_icon ? WIN_DRAG_ICON_SIDE + PLATE_GAP : 0) + gfx_text_width_n(GFX_BODY, d.label, label_bytes());
    const char *word = d.answered && d.op ? word_text(d.word) : "";
    if (*word) w += PLATE_GAP + gfx_text_width(GFX_SMALL, word);
    return w;
}

bool dnd_plate_rect(int x, int y, struct display_rect *out)
{
    if (!d.active) return false;
    int w = plate_width(), sw, sh;
    win_screen_size(&sw, &sh);
    int x0 = x + PLATE_DX, y0 = y + PLATE_DY;
    if (x0 + w > sw) x0 = x - 4 - w;
    if (y0 + PLATE_H > sh) y0 = y - 4 - PLATE_H;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    *out = (struct display_rect){ x0, y0, x0 + w, y0 + PLATE_H };
    return true;
}

void dnd_plate_draw(struct gfx_surface *s, int x, int y, bool dark)
{
    struct display_rect r;
    if (!dnd_plate_rect(x, y, &r)) return;
    d.plate = r;
    int w = r.x1 - r.x0;
    uint32_t text = dark ? UI_DS_DARK_TEXT : UI_DS_LIGHT_TEXT, dim = dark ? UI_DS_DARK_DIM : UI_DS_LIGHT_DIM;
    gfx_fill(s, r.x0, r.y0, w, PLATE_H, gui_accent_line());
    gfx_fill(s, r.x0 + 1, r.y0 + 1, w - 2, PLATE_H - 2, dark ? UI_DS_DARK_SURFACE : UI_DS_LIGHT_SURFACE);
    int cx = r.x0 + PLATE_PAD, ty = r.y0 + (PLATE_H - gfx_font_height(GFX_BODY)) / 2;
    if (d.has_icon) {
        for (int i = 0; i < WIN_DRAG_ICON_SIDE; i++)
            for (int j = 0; j < WIN_DRAG_ICON_SIDE; j++) {
                uint32_t c = d.icon[i * WIN_DRAG_ICON_SIDE + j];
                if (c >> 24) gfx_cells(s, cx + j, r.y0 + (PLATE_H - WIN_DRAG_ICON_SIDE) / 2 + i, 1, 1, c);
            }
        cx += WIN_DRAG_ICON_SIDE + PLATE_GAP;
    }
    cx += gfx_text_n(s, GFX_BODY, cx, ty, d.label, label_bytes(), text);
    const char *word = d.answered && d.op ? word_text(d.word) : "";
    if (*word) gfx_text(s, GFX_SMALL, cx + PLATE_GAP, r.y0 + (PLATE_H - gfx_font_height(GFX_SMALL)) / 2, word, dim);
}

/* The plate's content changed without the pointer moving: redraw where it was and where it will be */
static void plate_changed(void)
{
    int x, y;
    unsigned mods;
    dnd_host_pointer(&x, &y, &mods);
    struct display_rect r;
    if (d.plate.x1 > d.plate.x0) dnd_host_damage(d.plate);
    if (dnd_plate_rect(x, y, &r)) dnd_host_damage(r);
}

/* ---- the drag ---- */

static void post(int win, int type, int x, int y, unsigned mods)
{
    struct win_event ev = { .type = (uint8_t)type, .x = x, .y = y };
    if (type == WIN_EV_DRAG || type == WIN_EV_DROP) {
        ev.button = (uint8_t)d.kind;
        ev.mods = (uint8_t)(mods | (d.injected ? WIN_EV_INJECTED : 0));
        ev.down = (uint8_t)(type == WIN_EV_DRAG ? d.ops : (uint32_t)d.op);
        ev.key = d.count;
        ev.ch = type == WIN_EV_DRAG ? d.serial : tok.id;
    }
    dnd_host_post(win, &ev);
}

/* The window that may receive the drag at screen point x, y, with the pointer relative to it */
static bool target_at(int x, int y, struct dnd_window *out)
{
    bool found = d.kind == WIN_DRAG_PRIVATE ? dnd_host_window(d.source, out) : dnd_host_window_at(x, y, out);
    return found && !out->trusted && !out->restricted && out->uid == d.from.uid && !(d.injected && out->sandboxed);
}

/* The drag is over: the data goes (the token has its own), the plate goes */
static void finish(void)
{
    struct display_rect plate = d.plate;
    if (d.data) win_px_free(d.data, d.bytes);
    memset(&d, 0, sizeof(d));
    if (plate.x1 > plate.x0) dnd_host_damage(plate);
}

static void end_source(int op)
{
    struct win_event ev = { .type = WIN_EV_DRAG_END, .down = (uint8_t)op, .mods = d.injected ? WIN_EV_INJECTED : 0 };
    dnd_host_post(d.source, &ev);
}

void dnd_pointer(int x, int y, unsigned mods, bool injected)
{
    if (!d.active) return;
    bool turned = injected && !d.injected;
    d.injected |= injected;
    struct dnd_window t = { 0 };
    bool ok = target_at(x, y, &t);
    int id = ok ? t.id : 0;
    if (id != d.target) {
        if (d.target) post(d.target, WIN_EV_DRAG_LEAVE, 0, 0, 0);
        /* the pointer stays as it is until the new window answers; a drag starts with the arrow */
        uint32_t now = (uint32_t)(platform_time_us() / 1000);
        d.held = d.moved && dnd_pointer_refuses(now);
        d.moved = true;
        d.asked = now;
        d.target = id;
        d.answered = false;
        d.op = d.word = 0;
        plate_changed();
    } else if (id && t.x == d.x && t.y == d.y && mods == d.mods && !turned) {
        return;
    }
    d.x = t.x; d.y = t.y; d.mods = mods;
    if (id) post(id, WIN_EV_DRAG, t.x, t.y, mods);
}

void dnd_release(int x, int y, unsigned mods, bool injected)
{
    if (!d.active) return;
    dnd_pointer(x, y, mods, injected);
    int op = dnd_answered_op();
    if (op > 0) {
        token_drop();
        tok.id = ++next_token ? next_token : ++next_token;
        tok.window = d.target;
        struct dnd_window t;
        if (!dnd_host_window(d.target, &t)) { tok.id = 0; op = 0; }
        else {
            tok.owner = t.owner; tok.owner_serial = t.owner_serial; tok.sandboxed = t.sandboxed;
            tok.from = d.from; tok.kind = d.kind; tok.count = d.count; tok.bytes = d.bytes;
            tok.data = d.data;                  /* the data moves to the token */
            d.data = NULL;
            tok.expires = (uint32_t)(platform_time_us() / 1000) + TOKEN_MS;
            post(d.target, WIN_EV_DROP, d.x, d.y, d.mods);
            /* a question the target now asks must not open behind the source */
            if (d.kind != WIN_DRAG_PRIVATE) dnd_host_raise(d.target);
        }
    }
    if (op <= 0) {
        if (d.target) post(d.target, WIN_EV_DRAG_LEAVE, 0, 0, 0);
        dnd_host_refused();
    }
    end_source(op > 0 ? op : 0);
    finish();
}

void dnd_cancel(void)
{
    if (!d.active) return;
    if (d.target) post(d.target, WIN_EV_DRAG_LEAVE, 0, 0, 0);
    end_source(0);
    finish();
}

void dnd_window_gone(int win)
{
    if (tok.id && tok.window == win) token_drop();
    if (!d.active) return;
    if (win == d.source) {
        if (d.target && d.target != win) post(d.target, WIN_EV_DRAG_LEAVE, 0, 0, 0);
        finish();                                   /* nobody is left to tell */
    } else if (win == d.target) {
        d.target = 0;
        d.answered = false;
        d.op = d.word = 0;
        plate_changed();
    }
}

void dnd_tick(uint32_t now_ms)
{
    if (tok.id && ((int32_t)(now_ms - tok.expires) >= 0 || !task_alive(tok.owner, tok.owner_serial))) token_drop();
}

/* ---- the calls ---- */

/* The task that stands for the calling process */
static const struct task *caller(void) { return current_task->app ? &tasks[current_task->app] : current_task; }

/* WIN_DRAG_FILES: `count` absolute paths, each ending in NUL, filling `bytes` exactly */
static bool paths_valid(const char *data, uint32_t bytes, uint32_t count)
{
    uint32_t n = 0, at = 0;
    while (at < bytes) {
        uint32_t len = 0;
        while (at + len < bytes && data[at + len]) len++;
        if (at + len == bytes || len < 2 || len >= VPATH_MAX || data[at] != '/' || data[at + len - 1] == '/') return false;
        at += len + 1;
        n++;
    }
    return n == count;
}

int win_drag_begin(int id, const struct win_drag_desc *desc)
{
    if (!desc || desc->size != sizeof(*desc) || (desc->kind != WIN_DRAG_FILES && desc->kind != WIN_DRAG_PRIVATE) ||
        !desc->ops || (desc->ops & ~(uint32_t)(WIN_DRAG_OP_MOVE | WIN_DRAG_OP_COPY)) || !desc->count || !desc->data ||
        !desc->bytes || desc->bytes > WIN_DRAG_DATA_MAX)
        return -1;
    uint8_t *data = win_px_alloc(desc->bytes);
    if (!data) return -1;
    memcpy(data, desc->data, desc->bytes);                  /* checked on the copy */
    if (desc->kind == WIN_DRAG_FILES && !paths_valid((const char *)data, desc->bytes, desc->count)) {
        win_px_free(data, desc->bytes);
        return -1;
    }
    /* What a sandboxed app offers is checked against its own rights, outside the lock: it reads the file system */
    struct dnd_source from = { 0 };
    const struct proc *p = proc_current();
    bool checked = desc->kind == WIN_DRAG_FILES && p && (!p->is_system || p->restrict_level) &&
                   dnd_offer_ok((const char *)data, desc->bytes, desc->ops, &from);
    int r = -1;
    gui_lock();
    struct dnd_window w;
    unsigned button, mods;
    bool injected;
    int x, y;
    /* a system program that offers files is trusted with their names; an app of another maker only after the
     * sandbox's check of every one */
    if (!d.active && dnd_host_press_held(id, &button, &injected) && dnd_host_window(id, &w) && !w.trusted &&
        !w.restricted && !(desc->kind == WIN_DRAG_FILES && w.sandboxed && !checked)) {
        token_drop();
        d.active = true;
        d.injected = injected;
        d.source = id;
        d.from = from;
        d.from.owner = w.owner;
        d.from.owner_serial = w.owner_serial;
        d.from.uid = w.uid;
        d.serial = ++next_serial ? next_serial : ++next_serial;
        d.kind = desc->kind; d.ops = desc->ops; d.count = desc->count; d.bytes = desc->bytes;
        d.data = data;
        data = NULL;
        d.button = button;
        gui_clean_text(d.label, sizeof(d.label), desc->label);
        if (desc->icon) { memcpy(d.icon, desc->icon, sizeof(d.icon)); d.has_icon = true; }
        dnd_host_press_end(id);
        dnd_host_pointer(&x, &y, &mods);
        dnd_pointer(x, y, mods, injected);
        plate_changed();
        r = 0;
    }
    gui_unlock();
    if (data) win_px_free(data, desc->bytes);
    return r;
}

int win_drag_answer(int id, int op, int word)
{
    int r = -1;
    gui_lock();
    if (d.active && d.target == id && (op == WIN_DRAG_OP_NONE || op == WIN_DRAG_OP_MOVE || op == WIN_DRAG_OP_COPY) &&
        (op & ~(int)d.ops) == 0 && word >= WIN_DRAG_WORD_NONE && word <= WIN_DRAG_WORD_UNPIN) {
        if (!d.answered || d.op != op || d.word != word) {
            d.answered = true;
            d.op = op;
            d.word = word;
            plate_changed();
        }
        r = 0;
    }
    gui_unlock();
    return r;
}

/* Copy `count` paths as the receiver may see them: whole, or the names after the last '/' for a sandboxed app.
 * Returns the size; writes only if `out` has room (`max` bytes). */
static int copy_items(const uint8_t *data, uint32_t bytes, uint32_t kind, bool names_only, void *out, int max)
{
    if (kind != WIN_DRAG_FILES || !names_only) {
        if ((int)bytes <= max) memcpy(out, data, bytes);
        return (int)bytes;
    }
    int size = 0;
    for (int write = 0; write < 2; write++) {
        int at = 0;
        size = 0;
        while (at < (int)bytes) {
            const char *path = (const char *)data + at;
            int len = (int)strlen(path);
            const char *name = strrchr(path, '/') + 1;          /* every path is absolute */
            int n = (int)strlen(name) + 1;
            if (write) memcpy((char *)out + size, name, (size_t)n);
            size += n;
            at += len + 1;
        }
        if (size > max) break;                                  /* nothing is written */
    }
    return size;
}

static bool token_of_caller(uint32_t token)
{
    const struct task *me = caller();
    if (!token || tok.id != token || tok.owner != me->id || tok.owner_serial != me->serial) return false;
    if ((int32_t)((uint32_t)(platform_time_us() / 1000) - tok.expires) >= 0) { token_drop(); return false; }
    return true;
}

int win_drag_take(uint32_t token, void *out, int max)
{
    int r = -1;
    gui_lock();
    if (token_of_caller(token)) {
        r = copy_items(tok.data, tok.bytes, tok.kind, tok.sandboxed, out, max < 0 ? 0 : max);
        if (r <= max) token_drop();
    }
    gui_unlock();
    return r;
}

int win_drag_open(uint32_t token, int index)
{
    PATH_BUF(path);
    if (!path) return -1;
    struct dnd_source from;
    bool ok = false;
    gui_lock();
    if (!dnd_host_blocked() && token_of_caller(token) && tok.kind == WIN_DRAG_FILES && index >= 0 &&
        (uint32_t)index < tok.count && (uint32_t)index < DND_OPEN_MAX && !(tok.opened[index / 8] & (1u << index % 8))) {
        tok.opened[index / 8] |= (uint8_t)(1u << index % 8);
        const char *p = (const char *)tok.data;
        for (int i = 0; i < index; i++) p += strlen(p) + 1;
        strlcpy(path, p, VPATH_MAX);
        from = tok.from;
        ok = true;
    }
    gui_unlock();
    return ok ? dnd_file_open(&from, path) : -1;
}

/* Looking at the data while the drag is still on, to decide what to answer: for system programs only, and only
 * over their own window. Not by app id or name, which an app can choose, but by how it was loaded. */
static bool may_peek(void)
{
    const struct proc *p = proc_current();
    return !p || (p->is_system && !p->deny && !p->restrict_level);
}

int win_drag_peek(uint32_t serial, void *out, int max)
{
    int r = -1;
    gui_lock();
    const struct task *me = caller();
    struct dnd_window t;
    if (may_peek() && !session_shield() && !gui_trusted_prompt_showing() && d.active && serial == d.serial &&
        d.target && dnd_host_window(d.target, &t) && t.owner == me->id && t.owner_serial == me->serial &&
        me->uid == d.from.uid)
        r = copy_items(d.data, d.bytes, d.kind, false, out, max < 0 ? 0 : max);
    gui_unlock();
    return r;
}
