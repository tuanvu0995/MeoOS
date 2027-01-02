/* /dev/compose (include/compose_abi.h; docs/graphics/gpu-compositor.md): the display server describes a frame, a composer
 * process draws it into a buffer of /dev/gpu0, and the screen reads that buffer. The CPU path of the display
 * server stays complete and takes over whenever this one is not sure:
 *   - while the login or lock screen, a prompt or a trusted window is up, the composer is told nothing and the
 *     buffer it gave is let go;
 *   - when it ends, does not answer within DONE_US, or hands back something that is not right. After FAILS_MAX
 *     failures it is refused until "composer reset".
 *
 * What the composer sees is a buffer of this file's own ("export"), never the display server's scene itself,
 * which also holds the lock screen and prompts. It holds a copy of the scene, the pictures of the windows in a
 * transition and, with "composer mode windows", the pictures of all windows that can be seen, which the display
 * server draws there itself. Nothing of a trusted window, a prompt or the lock screen is ever put there.
 *
 * 'lock' guards everything here. The display server holds its own lock when it calls composer_take(), so
 * nothing here calls into the display server but gui_redraw(), which takes no lock. */
#include "winscale.h"
#include "proc.h"
#include "page.h"
#include "composer.h"
#include "compose_abi.h"
#include "compose_gate.h"
#include "devfile.h"
#include "gpu.h"
#include "ksync.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "win.h"
#include "../gui/gui_session.h"
#include "../gui/screencopy.h"

#define DONE_US         500000u     /* a wanted frame has to come back within this */
#define WAIT_MS         1000u       /* COMPOSE_WAIT answers -EAGAIN after this */
#define FAILS_MAX       3

#define L_MAP_SHARED    0x01u
#define L_MAP_TYPE      0x03u
#define L_PROT_READ     1u

/* The one buffer of a layer: kept while the file is open or a range maps it */
struct export {
    uint32_t refs;
    uint32_t *px;                   /* pages (screen_alloc), as nothing screen sized belongs in the heap */
    uint64_t bytes;                 /* a multiple of PAGE_SIZE */
    int w, h;                       /* of the screen */
    int rows;                       /* 2 h: the scene and the transition room; more: the window room */
    bool windows;                   /* a layer per window: the window room grows and shrinks */
    uint32_t generation;
};

/* A window buffer the composer may map (buffers 2 and up): referenced while it is here */
struct window_buffer {
    const void *px;                 /* NULL: a free slot */
    uint64_t bytes;
    uint32_t generation;            /* of the slot: a new buffer in it is a new generation */
};

/* A GPU buffer that layers may name (composer_gpu_live()) */
struct gpu_source {
    struct composer_gpu b;          /* b.bo: a reference, NULL: a free entry */
    bool refused;                   /* the composer's driver does not take it */
};

#define FLIP_BUFFERS 3              /* the display driver keeps at least as many mapped (include/display.h) */

static struct {
    struct rmutex lock;
    sem_t work;                             /* a frame may be wanted */
    uint32_t taken_mark, out_mark;          /* frames taken from the display server, and how many are out */
    uint64_t out_us;
    void (*wake)(void);                     /* composer_presented() asked to be told */
    bool open, failed;
    bool late;                              /* a frame is overdue: the CPU draws until the composer is back */
    uint64_t back_us, taken_us;             /* when a late composer may join again; when it took the frame */
    const struct proc *owner;
    uint32_t opened;                        /* which open() the role is: a descriptor of an earlier one is no more */
    struct export *export;
    const struct display *disp;             /* as the display server last passed it */
    bool wanted, resume;                    /* a frame is wanted; nothing was told since the CPU path had it */
    uint32_t seq, inflight;                 /* inflight: the frame the composer has, 0: none */
    struct display_rect damage[COMPOSE_DAMAGE_MAX], sent[COMPOSE_DAMAGE_MAX];
    int ndamage, nsent;
    struct compose_layer over[COMPOSE_LAYERS_MAX - 1];  /* above the bottom one, as last passed */
    int nover;
    bool partial;                           /* the bottom layer is a colour, not the scene */
    uint32_t desktop;
    struct display_rect upload[COMPOSE_UPLOAD_MAX];     /* of buffer 1, not told to the composer yet */
    int nupload;
    bool windows_wanted;                    /* "composer mode windows", the default: for the next composer */
    struct window_buffer window[COMPOSE_WINDOWS_MAX];
    uint32_t window_generations;
    struct compose_copy copy[COMPOSE_COPY_MAX];         /* buffer: 2 + the slot */
    int ncopy;
    bool takes_gpu;                         /* the composer asks with COMPOSE_WAIT_GPU */
    struct gpu_source gpu[COMPOSE_GPU_MAX];
    struct gpu_bo *flip[FLIP_BUFFERS];      /* the display driver may have these mapped: a reference each */
    struct gpu_bo *flipped;                 /* the one of them that flip_pages() took last, NULL: none */
    bool no_flip, unflipped;                /* refused once; the screen's own buffers have missed what was flipped */
    uint32_t flips;
    uint64_t copied_px;                     /* told to the composer, for "composer status" */
    uint32_t room_full, resizes, generation;
    uint64_t uploaded_px, composed_px;      /* told to the composer, for "composer status" */
    struct gpu_bo *shown;                   /* the buffer the screen reads, NULL: the display server's own */
    /* a screen that cannot read the composer's buffer: the display server's task copies from it */
    struct gpu_bo *pending;                 /* composed, not copied to the screen yet */
    bool copied;                            /* the screen holds a frame that was copied, or flipped to */
    uint32_t *staging;                      /* for a display without draw_begin(): a linear screen to present */
    uint64_t staging_bytes;
    struct damage_history *history;         /* the display server's */
    void (*screen_wake)(void);              /* the display server's */
    struct compose_done pending_took;
    uint32_t copies;
    bool by_copy;                           /* test builds, "composer copy on": as if there were no present_buffer() */
    bool stale;                             /* the CPU path's next frame has to be the whole screen */
    struct ktimer watchdog;
    bool armed;
    uint64_t due;                           /* platform_time_us() by which the wanted frame is late */
    uint32_t frames, fails;
    uint64_t wanted_us, asked_us, total_us, most_us;   /* asked_us: wanted_us of the frame in flight */  /* from "a frame is wanted" to "it is on the screen", of 'frames' */
    const char *why;                        /* the last failure */
#ifdef C3_TESTS
    uint32_t *expected;                     /* every rectangle handed for the screen, for "composer check" */
#endif
} g = { .lock = RMUTEX_INIT, .windows_wanted = true };

static void enter(void) { task_nokill_enter(); rmutex_lock(&g.lock); }
static void leave(void) { rmutex_unlock(&g.lock); task_nokill_leave(); }

/* ---- the export buffer ---- */

static void export_ref(void *obj)
{
    irq_state_t s = arch_irq_save();
    ((struct export *)obj)->refs++;
    arch_irq_restore(s);
}

static void export_unref(void *obj)
{
    struct export *e = obj;
    irq_state_t s = arch_irq_save();
    bool last = !--e->refs;
    arch_irq_restore(s);
    if (last) { screen_free(e->px, e->bytes); kfree(e); }
}

/* No .page: mapped whole at mmap(), and the pages stay the export buffer's (include/proc.h) */
static const struct vma_ops export_ops = { .ref = export_ref, .unref = export_unref };

static struct export *export_new(int w, int h, int rows)
{
    struct export *e = kmalloc_owner(sizeof(*e), OWNER_KERNEL);
    if (!e) return NULL;
    *e = (struct export){ .refs = 1, .w = w, .h = h, .rows = rows,
                          .bytes = ((uint64_t)w * rows * 4 + PAGE_SIZE - 1) &
                                   ~(uint64_t)(PAGE_SIZE - 1) };
    e->px = screen_alloc(e->bytes);             /* zeroed */
    if (!e->px) { kfree(e); return NULL; }
    e->generation = ++g.generation;
    return e;
}

/* ---- back to the CPU ---- */

/* A composed frame that is not going to the screen. Lock held. */
static void drop_pending(void)
{
    if (g.pending) gpu_bo_put(g.pending);
    g.pending = NULL;
}

/* The screen's driver forgets the buffers it was flipped to. Lock held. */
static void unflip(void)
{
    bool off = !g.flipped || g.disp->release_buffer();
    for (int i = 0; i < FLIP_BUFFERS; i++) {
        if (!g.flip[i]) continue;
        if (g.disp->forget_pages(g.flip[i]) && off) gpu_bo_put(g.flip[i]);
        else kprintf("[compose] the screen may still read a buffer: it is kept\n");
        g.flip[i] = NULL;
    }
    g.unflipped |= g.flipped != NULL;
    g.flipped = NULL;
}

/* Stop the screen reading the composer's buffer, or showing what was copied from one. Lock held. */
static void let_go(void)
{
    drop_pending();
    unflip();
    if (g.copied) {
        g.copied = false;
        g.stale = true;
    }
    if (!g.shown) return;
    if (g.disp->release_buffer()) gpu_bo_put(g.shown);
    else kprintf("[compose] the screen may still read a buffer: it is kept\n");
    g.shown = NULL;
    g.stale = true;
}

static void disarm(void)
{
    if (g.armed) ktimer_stop(&g.watchdog);
    g.armed = false;
}

/* Give this composer up. Lock held. 'counts': it is one of the FAILS_MAX failures. */
static void give_up(const char *why, bool counts)
{
    if (g.failed) return;
    g.failed = true;
    g.fails += counts;
    g.why = why;
    g.wanted = false;
    g.inflight = 0;
    disarm();
    let_go();
    kprintf("[compose] back to the CPU: %s\n", why);
    gui_redraw();
    sem_post(&g.work);
}

static void fail(const char *why) { give_up(why, true); }

/* Is the composer's end, seen as its descriptor closes, a failure? Not when it closed it itself or left with
 * status 0 with no frame in hand, and not when somebody ended it (the calling task is then not its own, or says
 * so). A fault, a memory limit, another status or a frame taken and never answered are. Lock held. */
static bool ended_badly(void)
{
    if (proc_current() != g.owner) return false;            /* killed: the reaper is closing */
    if (current_task->exit_set) {
        if (current_task->exit.reason == EXIT_KILLED) return false;
        if (current_task->exit.reason != EXIT_NORMAL || current_task->exit.code) return true;
    }
    return g.inflight != 0;
}

/* A frame is overdue. The CPU takes over at once; a composer that is only slow may join again when it shows up,
 * later after each time, and FAILS_MAX failures end it as before. Lock held. */
static void overdue(void)
{
    uint64_t now = platform_time_us();
    if (g.inflight)
        kprintf("[compose] a frame is late: the composer took it %u ms after it was wanted and has had it %u ms\n",
                (unsigned)((g.taken_us - g.asked_us) / 1000), (unsigned)((now - g.taken_us) / 1000));
    else
        kprintf("[compose] a frame is late: the composer has not asked for it in %u ms\n",
                (unsigned)((now - g.wanted_us) / 1000));
    if (g.fails + 1 >= FAILS_MAX) { fail("no frame in time"); return; }
    g.why = "no frame in time";
    g.back_us = now + (1000000ull << g.fails);      /* 1 s, then 2 s */
    g.fails++;
    g.late = true;
    g.wanted = false;                       /* 'inflight' stays: its COMPOSE_DONE says where the time went */
    disarm();
    let_go();
    kprintf("[compose] back to the CPU: no frame in time\n");
    gui_redraw();
    sem_post(&g.work);
}

/* The "timer" task */
static void late(void *arg)
{
    enter();
    /* A timer that was already firing when its frame came back, and another was wanted, is early: leave that
     * frame's own timer to it. */
    if (g.armed && platform_time_us() >= g.due) {
        g.armed = false;
        if (g.open && (g.wanted || g.inflight)) overdue();
    }
    leave();
}

/* ---- the display server's side ---- */

static void add_damage(struct display_rect r)
{
    if (g.ndamage < COMPOSE_DAMAGE_MAX) { g.damage[g.ndamage++] = r; return; }
    struct display_rect *u = &g.damage[0];
    for (int i = 1; i <= COMPOSE_DAMAGE_MAX; i++) {
        struct display_rect b = i < COMPOSE_DAMAGE_MAX ? g.damage[i] : r;
        if (b.x0 < u->x0) u->x0 = b.x0;
        if (b.y0 < u->y0) u->y0 = b.y0;
        if (b.x1 > u->x1) u->x1 = b.x1;
        if (b.y1 > u->y1) u->y1 = b.y1;
    }
    g.ndamage = 1;
}

static void want_frame(void)
{
    if (!g.wanted) g.wanted_us = platform_time_us();
    g.wanted = true;
    if (!g.armed) {
        g.armed = true;
        g.due = platform_time_us() + DONE_US;
        ktimer_start(&g.watchdog, DONE_US, false);
    }
    sem_post(&g.work);
}

static int64_t area_of(struct display_rect r) { return (int64_t)(r.x1 - r.x0) * (r.y1 - r.y0); }

static struct display_rect join(struct display_rect a, struct display_rect b)
{
    return (struct display_rect){ a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0,
                                  a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1 };
}

/* A rectangle of buffer 1 for the composer to upload. A full list joins the two entries that grow least:
 * uploading more than changed is only slower. Not so in the window room, where the windows' own pixels are
 * copied by the composer and the room's are stale (docs/graphics/gpu-compositor.md, "Window pixels"): an entry there is
 * never joined, and with no two others to join the composer starts again from a whole screen. Lock held. */
static void add_upload(struct display_rect r)
{
    if (g.nupload == COMPOSE_UPLOAD_MAX) {
        int room = g.export && g.export->windows ? 2 * g.export->h : INT32_MAX;
        int a = -1, b = -1;
        int64_t least = INT64_MAX;
        for (int i = 0; i < g.nupload; i++)
            for (int k = i + 1; k < g.nupload; k++) {
                struct display_rect j = join(g.upload[i], g.upload[k]);
                int64_t grows = area_of(j) - area_of(g.upload[i]) - area_of(g.upload[k]);
                if (j.y1 <= room && grows < least) { least = grows; a = i; b = k; }
            }
        if (a < 0) {
            g.nupload = g.ncopy = 0;
            g.resume = true;
            return;
        }
        g.upload[a] = join(g.upload[a], g.upload[b]);
        g.upload[b] = g.upload[--g.nupload];
    }
    g.upload[g.nupload++] = r;
}

/* ---- window buffers ---- */

bool win_px_ref(void *px, size_t bytes);

static unsigned pages_of(uint64_t bytes) { return (unsigned)(PAGE_ALIGN(bytes) / PAGE_SIZE); }

/* The slot of a window buffer, made (and the pages referenced) if there is none; -1: no slot free. Lock held,
 * and the display server's, so the pages are still the window's. */
static int window_slot(const void *px, uint64_t bytes)
{
    int free = -1;
    for (int i = 0; i < COMPOSE_WINDOWS_MAX; i++) {
        if (g.window[i].px == px) return g.window[i].bytes == bytes ? i : -1;
        if (!g.window[i].px && free < 0) free = i;
    }
    if (free < 0 || !win_px_ref((void *)px, bytes)) return -1;
    uint32_t gen = ++g.window_generations & 0xFFFFFu;
    if (!gen) gen = ++g.window_generations & 0xFFFFFu;
    g.window[free] = (struct window_buffer){ .px = px, .bytes = bytes, .generation = gen };
    return free;
}

static void window_drop(int i)
{
    page_free_n((void *)g.window[i].px, pages_of(g.window[i].bytes));
    g.window[i] = (struct window_buffer){ 0 };
}

/* ---- buffers the GPU drew ---- */

static struct gpu_source *gpu_source(uint32_t id)
{
    for (int i = 0; i < COMPOSE_GPU_MAX; i++)
        if (g.gpu[i].b.bo && g.gpu[i].b.id == id) return &g.gpu[i];
    return NULL;
}

static void gpu_source_drop(struct gpu_source *s)
{
    gpu_bo_put_later(s->b.bo);
    *s = (struct gpu_source){ 0 };
}

bool composer_gpu_takes(void) { return g.takes_gpu; }       /* a hint: read without the lock */

void composer_gpu_live(const struct composer_gpu *b, int n)
{
    enter();
    for (int i = 0; i < COMPOSE_GPU_MAX; i++) {
        bool live = false;
        for (int k = 0; k < n && !live; k++) live = g.gpu[i].b.id == b[k].id;
        if (g.gpu[i].b.bo && !live) gpu_source_drop(&g.gpu[i]);
    }
    for (int k = 0; k < n && g.open && !g.failed && !g.late; k++) {
        if (gpu_source(b[k].id)) continue;
        int i = 0;
        while (i < COMPOSE_GPU_MAX && g.gpu[i].b.bo) i++;
        if (i == COMPOSE_GPU_MAX) break;
        gpu_bo_ref(b[k].bo);
        g.gpu[i] = (struct gpu_source){ .b = b[k] };
    }
    leave();
}

bool composer_gpu_refused(uint32_t id)
{
    enter();
    const struct gpu_source *s = gpu_source(id);
    bool refused = s && s->refused;
    leave();
    return refused;
}

/* Let go of every window buffer and copy, and of the GPU's. Lock held. */
static void windows_drop(void)
{
    for (int i = 0; i < COMPOSE_GPU_MAX; i++)
        if (g.gpu[i].b.bo) gpu_source_drop(&g.gpu[i]);
    g.ncopy = 0;
    for (int i = 0; i < COMPOSE_WINDOWS_MAX; i++)
        if (g.window[i].px) window_drop(i);
}

bool composer_window_copy(const struct composer_copy *c)
{
    enter();
    struct export *e = g.export;
    bool ok = g.open && !g.failed && !g.late && e && e->windows && g.ncopy < COMPOSE_COPY_MAX && c->w > 0 &&
              c->h > 0 && c->sx >= 0 && c->sy >= 0 && c->sx + c->w <= c->stride &&
              (uint64_t)(c->sy + c->h) * (uint64_t)c->stride * 4 <= c->bytes && c->x >= 0 && c->y >= 0 &&
              c->x + c->w <= e->w && c->y + c->h <= e->rows - 2 * e->h;
    int slot = ok ? window_slot(c->px, c->bytes) : -1;
    if (slot >= 0) {
        g.copy[g.ncopy++] = (struct compose_copy){ .buffer = 2 + (uint32_t)slot, .generation = g.window[slot].generation,
                                                   .bytes = (uint32_t)g.window[slot].bytes, .src_x = c->sx,
                                                   .src_y = c->sy, .src_stride = c->stride, .x = c->x,
                                                   .y = c->y + 2 * e->h, .w = c->w, .h = c->h };
        g.copied_px += (uint64_t)c->w * (uint64_t)c->h;
    }
    leave();
    return slot >= 0;
}

void composer_windows_live(const void *const *front, const void *const *back, int n)
{
    enter();
    bool keep[COMPOSE_WINDOWS_MAX] = { false };
    int m = 0;
    for (int k = 0; k < g.ncopy; k++) {
        struct compose_copy c = g.copy[k];
        const void *px = g.window[c.buffer - 2].px;
        int slot = -1;
        for (int i = 0; i < n && slot < 0; i++) {
            if (front[i] == px) slot = (int)c.buffer - 2;
            else if (back[i] && back[i] == px) slot = window_slot(front[i], g.window[c.buffer - 2].bytes);
        }
        if (slot < 0) continue;                             /* the window is gone, or has other buffers */
        c.buffer = 2 + (uint32_t)slot;
        c.generation = g.window[slot].generation;
        keep[slot] = true;
        g.copy[m++] = c;
    }
    g.ncopy = m;
    for (int i = 0; i < COMPOSE_WINDOWS_MAX; i++) {
        bool live = keep[i];
        for (int k = 0; k < n && !live && g.window[i].px; k++)      /* the back too: it is the next front */
            live = front[k] == g.window[i].px || back[k] == g.window[i].px;
        if (g.window[i].px && !live) window_drop(i);
    }
    leave();
}

/* Turn the display server's layers into the composer's; pictures it passed go to the transition room, below
 * the scene. Lock held. */
static void set_over(const struct composer_layer *layers, int n)
{
    struct export *e = g.export;
    int room_h = e->rows - 2 * e->h;
    g.nover = 0;
    for (int i = 0; i < n && g.nover < COMPOSE_LAYERS_MAX - 1; i++) {
        const struct composer_layer *in = &layers[i];
        if (in->dw <= 0 || in->dh <= 0 || in->opacity <= 0) continue;
        struct compose_layer l = { .buffer = 1, .x = in->x, .y = in->y, .w = in->dw, .h = in->dh,
                                   .src_stride = e->w, .clip = { 0, 0, e->w, e->h },
                                   .opacity = (uint16_t)(in->opacity > COMPOSE_OPAQUE ? COMPOSE_OPAQUE : in->opacity),
                                   .flags = (uint16_t)(in->radius < 0 ? 0 : (unsigned)in->radius & COMPOSE_RADIUS) };
        if (in->gpu) {
            const struct gpu_source *s = gpu_source(in->gpu);
            if (!s || in->w <= 0 || in->h <= 0 || in->ax < 0 || in->ay < 0 || in->ax + in->w > in->stride ||
                s->b.offset + (uint64_t)(in->ay + in->h) * (uint64_t)in->stride * 4 > s->b.bo->map_size) continue;
            l.buffer = in->gpu;
            l.src_x = in->ax;
            l.src_y = in->ay;
            l.src_w = in->w;
            l.src_h = in->h;
            l.src_stride = in->stride;
        } else if (!in->px && !in->room) {
            l.flags |= COMPOSE_SCREEN;
        } else {
            int most = in->px ? e->h : room_h;
            if (in->w <= 0 || in->h <= 0 || in->ax < 0 || in->ay < 0 || in->w > e->w - in->ax ||
                in->h > most - in->ay) continue;
            l.src_x = in->ax;
            l.src_y = (in->px ? e->h : 2 * e->h) + in->ay;
            l.src_w = in->w;
            l.src_h = in->h;
            if (in->px) {
                for (int y = 0; y < in->h; y++)
                    memcpy(e->px + (size_t)(l.src_y + y) * e->w + l.src_x, in->px + (size_t)y * in->w,
                           (size_t)in->w * 4);
                add_upload((struct display_rect){ l.src_x, l.src_y, l.src_x + in->w, l.src_y + in->h });
            }
        }
        g.over[g.nover++] = l;
    }
}

/* A rectangle of the screen, cut to it; false if nothing is left */
static bool on_screen(struct display_rect *r, int w, int h)
{
    if (r->x0 < 0) r->x0 = 0;
    if (r->y0 < 0) r->y0 = 0;
    if (r->x1 > w) r->x1 = w;
    if (r->y1 > h) r->y1 = h;
    return r->x0 < r->x1 && r->y0 < r->y1;
}

bool composer_ready(void) { return g.open && !g.failed && !g.late && (g.shown || g.copied); }     /* a hint: read without the lock */

#ifdef C3_TESTS
static const struct display *flip_test_display(const struct display *real);
#endif

enum composer_taken composer_take(const struct display *disp, const struct composer_frame *f)
{
    enter();
#ifdef C3_TESTS
    disp = flip_test_display(disp);
#endif
    g.disp = disp;
    g.history = f->history;
    g.screen_wake = f->wake;
#ifdef C3_TESTS
    /* The scene holds pointer and notifications only for the length of this call: keep what the screen gets */
    for (int i = 0; g.expected && !f->partial && i < f->n_changed; i++) {
        struct display_rect c = f->changed[i];
        if (!on_screen(&c, disp->mode.width, disp->mode.height)) continue;
        for (int y = c.y0; y < c.y1; y++)
            memcpy(g.expected + (size_t)y * disp->mode.width + c.x0,
                   (const uint8_t *)f->scene + (size_t)y * f->pitch + c.x0 * 4, (size_t)(c.x1 - c.x0) * 4);
    }
#endif
    struct export *e = g.export;
    bool taken = false, all = false, dropped = false;
    if (g.open && !g.failed && !g.late && e && e->w == disp->mode.width && e->h == disp->mode.height) {
        bool whole = false;
        for (int i = 0; i < f->n_damage; i++)
            whole |= f->damage[i].x0 <= 0 && f->damage[i].y0 <= 0 && f->damage[i].x1 >= e->w &&
                     f->damage[i].y1 >= e->h;
        if (f->secure) {
            g.wanted = false;
            g.inflight = 0;                 /* what is being composed now is not wanted any more */
            disarm();
            let_go();
            windows_drop();                 /* the composer unmaps the windows at its next frame */
            g.resume = true;
        } else if (g.resume && !whole) {
            gui_redraw();                   /* the composer starts again from a screen drawn whole */
        } else {
            if (g.resume) {                 /* what it was not told while the CPU had the screen */
                g.nupload = 0;
                add_upload((struct display_rect){ 0, 0, e->w, e->rows });
                g.resume = false;
            }
            for (int i = 0; i < f->n_changed; i++) {
                struct display_rect c = f->changed[i];
                if (!on_screen(&c, e->w, e->h)) continue;
                for (int y = c.y0; y < c.y1; y++)
                    memcpy(e->px + (size_t)y * e->w + c.x0,
                           (const uint8_t *)f->scene + (size_t)y * f->pitch + c.x0 * 4, (size_t)(c.x1 - c.x0) * 4);
                add_upload(c);
            }
            if (g.resume) gui_redraw();     /* add_upload() could not keep the list: from a whole screen */
        }
        if (!f->secure && !g.resume) {
            for (int i = 0; i < f->n_damage; i++) {
                struct display_rect c = f->damage[i];
                if (on_screen(&c, e->w, e->h)) add_damage(c);
            }
            g.partial = f->partial;
            g.desktop = f->desktop;
            set_over(f->layers, f->n_layers);
            g.taken_mark++;
            want_frame();
            taken = true;
        }
    }
    if (f->partial) {                       /* there is no whole picture to present: the next frame draws one */
        if (!taken) { gui_redraw(); dropped = true; }
    } else if (!taken && g.stale) {         /* the screen's own memory has not seen the composer's frames */
        g.stale = false;                    /* the display server keeps at it until the whole screen is out */
        all = true;
    }
    leave();
    return dropped ? COMPOSER_DROPPED : taken ? COMPOSER_TAKEN : all ? COMPOSER_PRESENT_ALL : COMPOSER_NOT;
}

uint32_t composer_mark(void)
{
    enter();
    uint32_t m = g.taken_mark;
    leave();
    return m;
}

int composer_presented(uint32_t mark, uint64_t *when_us, void (*wake)(void))
{
    enter();
    int r = 0;
    if ((int32_t)(g.out_mark - mark) >= 0) { *when_us = g.out_us; r = 1; }
    else if (!g.open || g.failed || g.late || (!g.wanted && !g.inflight)) r = -1;
    else g.wake = wake;
    leave();
    return r;
}

void composer_drop(void)
{
    enter();
    g.nover = 0;
    g.ndamage = 0;
    g.inflight = 0;                 /* its COMPOSE_DONE is answered with -EAGAIN */
    drop_pending();
    g.wanted = false;
    g.resume = true;
    disarm();
    leave();
}

/* ---- the window room ---- */

bool composer_room_get(struct composer_room *room)
{
    enter();
    struct export *e = g.export;
    bool ok = composer_ready() && e && e->windows;
    if (ok) {
        export_ref(e);
        *room = (struct composer_room){ .hold = e, .px = e->px + (size_t)2 * e->h * e->w, .w = e->w,
                                        .h = e->rows - 2 * e->h };
    }
    leave();
    return ok;
}

#ifdef C3_TESTS
bool composer_test_direct(void) { return composer_ready() && g.shown; }  /* gui/frame_gtest.c */
#endif

bool composer_busy(void)
{
    enter();
    bool busy = g.open && !g.failed && !g.late && (g.wanted || g.inflight);
    leave();
    return busy;
}

bool composer_room_resize(int rows)
{
    enter();
    struct export *old = g.export, *e = NULL;
    bool ok = g.open && !g.failed && !g.late && old && old->windows;
    if (ok && rows > COMPOSE_WINDOW_SCREENS * old->h) rows = COMPOSE_WINDOW_SCREENS * old->h;
    if (ok && rows >= 0 && 2 * old->h + rows != old->rows) {
        e = export_new(old->w, old->h, 2 * old->h + rows);
        if (e) {
            e->windows = true;
            g.export = e;
            export_unref(old);                  /* kept while the composer or the display server holds it */
            g.resume = true;                    /* all of it has to be drawn and uploaded again */
            g.nover = g.nupload = g.ncopy = 0;
            g.resizes++;
        }
        ok = e != NULL;
    }
    leave();
    return ok;
}

void composer_room_put(struct composer_room *room)
{
    if (room->hold) export_unref(room->hold);
    *room = (struct composer_room){ 0 };
}

void composer_room_changed(int x, int y, int w, int h)
{
    enter();
    struct export *e = g.export;
    if (e && e->windows) {
        struct display_rect r = { x, y, x + w, y + h };
        if (on_screen(&r, e->w, e->rows - 2 * e->h)) {
            r.y0 += 2 * e->h;
            r.y1 += 2 * e->h;
            add_upload(r);
        }
    }
    leave();
}

void composer_room_full(void) { g.room_full++; }        /* the display server alone writes it */

/* ---- the composer's side ---- */

static long compose_wait(struct proc *p, uint64_t uarg, bool takes_gpu)
{
    uint64_t t0 = platform_time_us();
    for (;;) {
        enter();
        if (g.failed) { leave(); return -C3_EPIPE; }
        if (g.late && platform_time_us() >= g.back_us) {
            g.late = false;
            g.inflight = 0;
            g.resume = true;                /* from a screen drawn whole */
            kprintf("[compose] the composer is back\n");
            gui_redraw();
        }
        if (takes_gpu && !g.takes_gpu) {
            g.takes_gpu = true;
            gui_redraw();                   /* its windows' GPU pictures become layers */
        }
        if (g.wanted && !g.inflight) break;
        leave();
        if (task_kill_pending()) return -C3_EINTR;
        if (platform_time_us() - t0 > WAIT_MS * 1000ull) return -C3_EAGAIN;
        sem_wait_timeout(&g.work, 100);
    }
    struct export *e = g.export;
    struct compose_frame *f = kmalloc_owner(sizeof(*f), OWNER_KERNEL);    /* too large for the stack */
    if (!f) { leave(); return -C3_ENOMEM; }
    memset(f, 0, sizeof(*f));
    f->seq = g.inflight = ++g.seq ? g.seq : ++g.seq;
    f->width = (uint32_t)e->w;
    f->height = (uint32_t)e->h;
    f->ndamage = (uint32_t)g.ndamage;
    for (int i = 0; i < g.ndamage; i++) {
        int32_t r[4] = { g.damage[i].x0, g.damage[i].y0, g.damage[i].x1, g.damage[i].y1 };
        memcpy(f->damage[i], r, sizeof(r));
    }
    f->layers[0] = (struct compose_layer){ .w = e->w, .h = e->h, .clip = { 0, 0, e->w, e->h },
                                           .opacity = COMPOSE_OPAQUE };
    if (g.partial) {
        f->layers[0].colour = g.desktop;
    } else {
        f->layers[0].buffer = 1;
        f->layers[0].src_w = f->layers[0].src_stride = e->w;
        f->layers[0].src_h = e->h;
    }
    memcpy(f->layers + 1, g.over, (size_t)g.nover * sizeof(g.over[0]));
    f->nlayers = 1 + (uint32_t)g.nover;
    f->rows = (uint32_t)e->rows;
    f->generation = e->generation;
    for (int i = 0; i < g.ndamage; i++) g.composed_px += (uint64_t)area_of(g.damage[i]);
    for (int i = 0; i < g.nupload; i++) g.uploaded_px += (uint64_t)area_of(g.upload[i]);
    f->nupload = (uint32_t)g.nupload;
    for (int i = 0; i < g.nupload; i++) {
        int32_t r[4] = { g.upload[i].x0, g.upload[i].y0, g.upload[i].x1, g.upload[i].y1 };
        memcpy(f->upload[i], r, sizeof(r));
    }
    g.nupload = 0;
    f->ncopy = (uint32_t)g.ncopy;
    memcpy(f->copy, g.copy, (size_t)g.ncopy * sizeof(g.copy[0]));
    g.ncopy = 0;
    for (int i = 0; i < COMPOSE_WINDOWS_MAX; i++) f->window_generation[i] = g.window[i].generation;
    for (int i = 0; i < COMPOSE_GPU_MAX; i++)
        if (g.gpu[i].b.bo && !g.gpu[i].refused)
            f->gpu[f->ngpu++] = (struct compose_gpu){ .id = g.gpu[i].b.id, .bytes = g.gpu[i].b.bo->size,
                                                      .offset = g.gpu[i].b.offset };
    memcpy(g.sent, g.damage, sizeof(g.sent));
    g.nsent = g.ndamage;
    g.ndamage = 0;
    g.wanted = false;
    g.asked_us = g.wanted_us;
    g.taken_us = platform_time_us();
    leave();
    size_t n = takes_gpu ? sizeof(*f) : offsetof(struct compose_frame, ngpu);
    long r = copy_to_user(p, uarg, f, n) ? -C3_EFAULT : 0;
    kfree(f);
    return r;
}

/* The frame in flight is on the screen. Lock held. */
static void frame_out(void)
{
    g.stale = false;
    g.inflight = 0;
    g.out_mark = g.taken_mark;          /* composer_take() is not called while a frame is in flight */
    g.out_us = platform_time_us();
    if (g.wake) { void (*wake)(void) = g.wake; g.wake = NULL; wake(); }
    g.frames++;
    uint64_t took = g.out_us - g.asked_us;
    g.total_us += took;
    if (took > g.most_us) g.most_us = took;
    disarm();
    if (g.wanted) want_frame();         /* damage came in meanwhile */
}

static const void *bo_page(void *bo, uint64_t off) { return gpu_bo_page(bo, off); }

/* Is every page of a screen there? Looked at before anything is drawn from the buffer. */
static bool readable(struct gpu_bo *bo, uint64_t bytes)
{
    if (bo->map_size < bytes) return false;
    for (uint64_t off = 0; off < bytes; off += PAGE_SIZE)
        if (!gpu_bo_page(bo, off)) return false;
    return true;
}

#ifdef C3_TESTS
/* "composer flip on": a display that flips, for the tests. What is flipped to is copied to the real one at its
 * "vertical blank", three looks later. */
static struct display flip_test;
static bool flip_test_on;
static struct {
    struct display_pages image;
    int looks;
    void *known[FLIP_BUFFERS];
    uint32_t refused;                       /* calls that broke the rules of include/display.h */
} ft;

static int ft_flip(const struct display_pages *image, const struct display_rect *changed, int n, void (*wake)(void))
{
    (void)changed; (void)n;
    if (ft.looks) { wake(); return 0; }
    int i = 0;
    while (i < FLIP_BUFFERS && ft.known[i] != image->obj) i++;
    for (int k = 0; k < FLIP_BUFFERS && i == FLIP_BUFFERS; k++) if (!ft.known[k]) ft.known[i = k] = image->obj;
    if (i == FLIP_BUFFERS) { ft.refused++; return -1; }
    ft.image = *image;
    ft.looks = 3;
    return 1;
}
static bool ft_done(void (*wake)(void))
{
    if (ft.looks && --ft.looks) { wake(); return false; }
    const struct display_mode *m = &flip_test.mode;
    uint32_t *px = screen_alloc((size_t)m->width * m->height * 4);
    if (!px) return true;
    if (screen_copy_pages(px, m->width * 4, ft.image.page, ft.image.obj, ft.image.bytes, m->width, m->height,
                          &(struct display_rect){ 0, 0, m->width, m->height }, 1))
        flip_test.present(px, m->width * 4, NULL, 0);
    screen_free(px, (size_t)m->width * m->height * 4);
    return true;
}
static bool ft_forget(void *obj)
{
    for (int i = 0; i < FLIP_BUFFERS; i++) if (ft.known[i] == obj) { ft.known[i] = NULL; return true; }
    ft.refused++;
    return false;
}
static bool ft_release(void) { ft.looks = 0; return true; }

static const struct display *flip_test_display(const struct display *real)
{
    if (!flip_test_on) return real;
    flip_test = *real;
    flip_test.flip_pages = ft_flip;
    flip_test.flip_done = ft_done;
    flip_test.forget_pages = ft_forget;
    flip_test.release_buffer = ft_release;
    flip_test.present_buffer = NULL;
    return &flip_test;
}
#endif

/* The pending frame by a page flip, without a copy. 1: it is on the screen; 0: later, the display wakes the loop;
 * -1: the display takes none, copy. Lock held, the display server's task. */
static int flip_pending(void)
{
    const struct display *d = g.disp;
    const int pitch = g.export->w * 4;
    if (!d->flip_pages || g.by_copy || g.no_flip || pitch % 64) return -1;
    if (g.flipped != g.pending) {
        int at = -1;
        for (int i = 0; i < FLIP_BUFFERS; i++) if (g.flip[i] == g.pending) at = i;
        for (int i = 0; i < FLIP_BUFFERS && at < 0; i++) if (!g.flip[i]) at = i;
        for (int i = 0; i < FLIP_BUFFERS && at < 0; i++)
            if (g.flip[i] != g.flipped && d->forget_pages(g.flip[i])) { gpu_bo_put(g.flip[i]); g.flip[i] = NULL; at = i; }
        const struct display_pages image = { .page = bo_page, .obj = g.pending, .bytes = g.pending->map_size, .pitch = pitch };
        int r = at < 0 ? -1 : d->flip_pages(&image, g.sent, g.nsent, g.screen_wake);
        if (!r) return 0;
        if (r > 0 && !g.flip[at]) { gpu_bo_ref(g.pending); g.flip[at] = g.pending; }
        if (r < 0) {
            kprintf("[compose] the screen does not flip to the composer's buffer: it is copied\n");
            g.no_flip = true;
            unflip();
            return -1;
        }
        g.flipped = g.pending;
        g.flips++;
    }
    return d->flip_done(g.screen_wake) ? 1 : 0;     /* until then the buffer before is still being read */
}

/* The display server's task (include/composer.h). Every call into the display is made here, as for its own
 * frames, so no frame of the CPU path can come between: the lock screen and prompts drop a pending frame first. */
void composer_show(void)
{
    static struct display_rect r[COMPOSE_DAMAGE_MAX + DH_FRAMES * DH_RECTS];      /* this task alone */
    if (!g.pending) return;             /* a look without the lock: compose_done() wakes the loop after it sets it */
    enter();
    struct export *e = g.export;
    const struct display *d = g.disp;
    if (!g.pending || g.failed || g.late || !g.inflight || !e) { leave(); return; }
    uint64_t bytes = (uint64_t)e->w * e->h * 4;
    uint32_t age = 1, *to = NULL;
    int pitch = e->w * 4;
    int flipped = g.nsent ? flip_pending() : -1;
    if (!flipped) { leave(); return; }
    if (flipped < 0 && g.unflipped && g.nsent) {        /* the screen's own buffers have missed what was flipped */
        g.sent[0] = (struct display_rect){ 0, 0, e->w, e->h };
        g.nsent = 1;
    }
    if (flipped < 0 && g.nsent) {
        if (d->draw_begin) {
            to = d->draw_begin(&age, g.screen_wake);
            if (!to) { leave(); return; }               /* a flip is pending: woken when it is not */
            pitch = d->mode.pitch;
        } else {
            if (!g.staging && (g.staging = screen_alloc(bytes))) g.staging_bytes = bytes;
            if (!(to = g.staging)) { fail("no memory to copy the frame"); leave(); return; }
            if (d->buffer_age) age = d->buffer_age();
        }
        memcpy(r, g.sent, (size_t)g.nsent * sizeof(r[0]));
        int n = dh_replay(g.history, age, r + g.nsent);
        if (n < 0) { r[0] = (struct display_rect){ 0, 0, e->w, e->h }; n = 1; }
        else n += g.nsent;
        uint64_t t0 = platform_time_us();
        bool copied = screen_copy_pages(to, pitch, bo_page, g.pending, g.pending->map_size, e->w, e->h, r, n);
        if (d->draw_begin) d->draw_end();               /* follows every draw_begin() */
        else if (copied) {
            if (d->try_present) {
                if (!d->try_present(to, pitch, r, n, g.screen_wake)) { leave(); return; }
            } else d->present(to, pitch, r, n);
        }
        if (!copied) { fail("the composed buffer cannot be read"); leave(); return; }
        dh_record(g.history, g.sent, g.nsent);
        g.unflipped = false;
        g.copies++;
        g.pending_took.copy_us += (uint32_t)(platform_time_us() - t0);
    }
    g.copied = true;
    drop_pending();
    frame_out();
    leave();
}

static long compose_done(struct proc *p, uint64_t uarg)
{
    struct compose_done d;
    if (copy_from_user(p, &d, uarg, sizeof(d))) return -C3_EFAULT;
    task_nokill_enter();
    struct gpu_bo *bo = gpu_bo_of(p, d.gpu_fd, d.handle);
    long r = 0;
    enter();
    if (g.failed) {
        r = -C3_EPIPE;
    } else if (g.late) {
        if (g.inflight && d.seq == g.inflight)
            kprintf("[compose] the late frame came after %u ms: taken after %u, upload %u, submit %u, fence %u, "
                    "copy %u ms\n", (unsigned)((platform_time_us() - g.asked_us) / 1000),
                    (unsigned)((g.taken_us - g.asked_us) / 1000), d.upload_us / 1000, d.submit_us / 1000,
                    d.fence_us / 1000, d.copy_us / 1000);
        g.inflight = 0;
        r = -C3_EAGAIN;
    } else if (!g.inflight) {
        r = -C3_EAGAIN;                     /* the CPU path took over meanwhile: the frame is dropped */
    } else if (d.seq != g.inflight) {
        fail("a frame that was not asked for");
        r = -C3_EINVAL;
    } else if (g.pending) {
        fail("a frame answered twice");
        r = -C3_EINVAL;
    } else if (g.disp->flip_pages || !g.disp->present_buffer || g.by_copy) {
        /* the display server flips to it or copies it (composer_show()): the composer goes on meanwhile, and is asked for no
         * other frame until that is done */
        if (!bo || !readable(bo, (uint64_t)g.export->w * g.export->h * 4)) {
            fail("not a buffer of the screen's size");
            r = -C3_EINVAL;
        } else {
            if (g.shown) let_go();                  /* "composer copy" was just switched on */
            g.pending = bo;
            g.pending_took = d;
            bo = NULL;
            g.screen_wake();
        }
    } else if (!bo || bo->map_size < (uint64_t)g.export->w * g.export->h * 4 || !gpu_bo_memory(bo)) {
        fail("not a buffer of the screen's size");
        r = -C3_EINVAL;
    } else if (!g.disp->present_buffer(gpu_bo_memory(bo), g.sent, g.nsent)) {
        g.shown = bo;                       /* it may be read by now: let_go() sorts it out */
        bo = NULL;
        fail("the screen refused the buffer");
        r = -C3_EIO;
    } else {
        struct gpu_bo *old = g.shown;
        g.shown = bo;
        bo = old;
        g.copied = false;
        frame_out();
    }
    leave();
    if (bo) gpu_bo_put(bo);
    task_nokill_leave();
    return r;
}

static long compose_buffer(struct proc *p, uint32_t id, bool refuse)
{
    task_nokill_enter();
    enter();
    struct gpu_source *s = g.failed ? NULL : gpu_source(id);
    struct gpu_bo *bo = NULL;
    if (s && refuse) {
        s->refused = true;
        kprintf("[compose] the composer cannot read a program's GPU buffer: it is copied\n");
        gui_redraw();
    } else if (s) {
        gpu_bo_ref(bo = s->b.bo);
    }
    leave();
    long r = s ? 0 : -C3_ENOENT;
    if (bo) {
        r = gpu_bo_fd(bo, p);
        gpu_bo_put(bo);
    }
    task_nokill_leave();
    return r;
}

static long compose_ioctl(void *obj, unsigned long req, uint64_t arg, struct proc *p)
{
    if (p != g.owner) return -C3_EPERM;
    if (req == COMPOSE_WAIT || req == COMPOSE_WAIT_GPU) return compose_wait(p, arg, req == COMPOSE_WAIT_GPU);
    if (req == COMPOSE_BUFFER || req == COMPOSE_REFUSE) return compose_buffer(p, (uint32_t)arg, req == COMPOSE_REFUSE);
    if (req == COMPOSE_DONE) return compose_done(p, arg);
    return -C3_ENOTTY;
}

/* Nothing to count: each page mapped holds its own reference. But without operations the range would be taken for
 * a window surface of the process, which munmap() refuses. */
static void window_ref(void *obj) { (void)obj; }
static const struct vma_ops window_ops = { .ref = window_ref, .unref = window_ref };

/* A window buffer, read-only: its pages are referenced by the mapping, as an app's own mapping of them is
 * (proc/sys_c3.c), so they outlive the window if need be. Only the generation the frame named. */
static long window_mmap(struct proc *p, uint64_t hint, uint64_t len, uint64_t flags, uint64_t off)
{
    uint64_t slot = (off >> 32) - 2;
    uint32_t gen = (uint32_t)(off >> 12) & 0xFFFFFu;
    if (slot >= COMPOSE_WINDOWS_MAX || (off & 0xFFFu) != 0 || !len) return -C3_EINVAL;
    task_nokill_enter();
    rmutex_lock(&g.lock);
    const struct window_buffer *b = &g.window[slot];
    void *px = (void *)b->px;
    bool ok = px && b->generation == gen && len <= PAGE_ALIGN(b->bytes) && win_px_ref(px, len);
    rmutex_unlock(&g.lock);
    long at = -C3_EINVAL;
    if (ok) {
        bool locked = proc_mm_lock(p);
        at = proc_mmap_place(p, hint, len, flags);
        unsigned n = pages_of(len);
        if (at >= 0 && !vma_add_object(p, (uint64_t)at, (uint64_t)at + len, MM_R | MM_NOWRITE, &window_ops, NULL, 0))
            at = -C3_ENOMEM;
        if (at < 0) page_free_n(px, n);
        for (unsigned i = 0; at >= 0 && i < n; i++)
            if (mm_map(&p->mem->mm, (uint64_t)at + (uint64_t)i * PAGE_SIZE, (uint8_t *)px + (size_t)i * PAGE_SIZE, MM_R)) {
                page_free_n((uint8_t *)px + (size_t)i * PAGE_SIZE, n - i);     /* the pages not mapped */
                vma_remove(p, (uint64_t)at, (uint64_t)at + len);
                at = -C3_ENOMEM;
            }
        proc_mm_unlock(p, locked);
    }
    task_nokill_leave();
    return at;
}

static long compose_mmap(void *obj, struct proc *p, const uint64_t *a, uint64_t len)
{
    uint64_t prot = a[2], flags = a[3], off = a[5];
    if (p != g.owner) return -C3_EPERM;
    if (prot != L_PROT_READ) return -C3_EACCES;
    if ((flags & L_MAP_TYPE) != L_MAP_SHARED) return -C3_EINVAL;
    if (off >> 32 >= 2) return window_mmap(p, a[0], len, flags, off);
    if (off != COMPOSE_OFFSET(1)) return -C3_EINVAL;
    enter();
    struct export *e = g.export;                /* the buffer of the frames from now on */
    if (e) export_ref(e);
    leave();
    if (!e || len > e->bytes) {
        if (e) export_unref(e);
        return -C3_EINVAL;
    }
    task_nokill_enter();
    bool locked = proc_mm_lock(p);
    long at = proc_mmap_place(p, a[0], len, flags);
    if (at >= 0) {
        export_ref(e);
        if (!vma_add_object(p, (uint64_t)at, (uint64_t)at + len, MM_R | MM_NOWRITE, &export_ops, e, 0)) {
            export_unref(e);
            at = -C3_ENOMEM;
        }
        for (uint64_t o = 0; at >= 0 && o < len; o += PAGE_SIZE)
            if (mm_map(&p->mem->mm, (uint64_t)at + o, (uint8_t *)e->px + o, MM_R | MM_KEEP | MM_SHARED)) {
                vma_remove(p, (uint64_t)at, (uint64_t)at + len);
                at = -C3_ENOMEM;
            }
    }
    proc_mm_unlock(p, locked);
    task_nokill_leave();
    export_unref(e);
    return at;
}

/* Who may compose: a program of the system image run by root; the permission gate lets no other. Two builds take
 * a program on the disk as well, because the Vulkan composer cannot be in the image (it needs the dynamic loader)
 * and the permission and the signed package it needs are Planned: a test build from any process of root, and a
 * test image with COMPOSER_ROOT=1 from the narrow set of include/compose_gate.h. */
/* The gate of /dev/compose (include/compose_gate.h). The device itself asks no permission: this is the check. */
#ifdef C3_TESTS
static bool may_compose(const struct proc *p) { return p->composer || current_task->uid == 0; }
#else
static bool may_compose(const struct proc *p)
{
    struct compose_caller c = { .uid = current_task->uid, .role = p->composer, .is_system = p->is_system };
#ifdef COMPOSER_ROOT
    if (!c.uid && !c.is_system) {
        c.confined = proc_confined(p) || p->helper;
        c.restricted = p->restrict_level || p->deny;
        c.roots_file = proc_file_is_roots(p->exe);
    }
#endif
    return compose_may(&c);
}
#endif
static int compose_open(void *ctx, const struct proc *p, int flags, void **obj)
{
    if (!p || !may_compose(p)) return -C3_EPERM;
    int w, h;
    win_screen_pixels(&w, &h);
    enter();
    int r = 0;
    if (g.open || g.fails >= FAILS_MAX) r = -C3_EBUSY;
    else if (!(g.export = export_new(w, h, 2 * h))) r = -C3_ENOMEM;
    else {
        g.export->windows = g.windows_wanted;
        g.open = true;
        g.failed = g.late = false;
        g.owner = p;
        g.opened++;
        g.wanted = false;
        g.resume = true;
        g.inflight = 0;
        g.ndamage = g.nupload = 0;
        g.nover = 0;
        g.partial = false;
        g.takes_gpu = g.no_flip = false;
        if (!g.opened) g.opened = 1;
        *obj = (void *)(uintptr_t)g.opened;
    }
    leave();
    if (!r) gui_redraw();
    return r;
}

/* The role ends; the lock is held and a composer is there */
static void role_end(const char *why, bool counts)
{
    give_up(why, counts);
    g.open = false;
    g.owner = NULL;
    windows_drop();
    export_unref(g.export);
    g.export = NULL;
    if (g.staging) screen_free(g.staging, g.staging_bytes);
    g.staging = NULL;
}

static void compose_close(void *obj)
{
    enter();
    if (g.open && obj == (void *)(uintptr_t)g.opened) role_end("the composer ended", ended_badly());
    leave();
}

/* A process that ends, or runs another program, is the composer no longer. Its descriptor may live on: inherited
 * by another process, or open in the new program, which struct proc does not tell from the old one. */
void composer_proc_end(const struct proc *p)
{
    enter();
    if (g.open && g.owner == p) role_end("the composer ended", ended_badly());
    leave();
}

bool composer_may_submit(const struct proc *p)
{
    const struct compose_caller c = { .uid = p->uid, .role = p->composer };
    enter();
    bool may = compose_may_submit(&c, g.open && g.owner == p, g.failed);
    leave();
    return may;
}

static const struct fdops compose_ops = { .open = compose_open, .close = compose_close, .ioctl = compose_ioctl,
                                          .mmap = compose_mmap };

void composer_forget_failures(void)
{
    enter();
    g.fails = 0;
    g.why = NULL;
    leave();
}

void composer_init(void)
{
    sem_init(&g.work, 0);
    g.watchdog = (struct ktimer){ .fn = late };
    if (devfile_register("compose", &compose_ops, NULL, PERM_NONE, 0)) kprintf("[compose] cannot make /dev/compose\n");
#ifdef COMPOSER_ROOT
    kprintf("[compose] COMPOSER_ROOT: a test image, a program of root on the disk may compose\n");
#endif
}

#ifdef C3_TESTS
/* Does the screen hold what the display server handed for it, whichever path took it there? */
static int check_screen(void)
{
    /* with a layer per window the display server has no whole picture to compare with */
    if (!vgpu_display_matches || (g.export && g.export->windows)) return -1;
    if (!g.expected) {
        int w, h;
        win_screen_pixels(&w, &h);
        uint32_t *buf = screen_alloc((size_t)w * h * 4);
        if (!buf) return -1;
        g.expected = buf;                   /* stays until the next start */
        gui_redraw();                       /* all of the screen is handed over once */
    }
    task_sleep(700);
    return vgpu_display_matches(g.expected);
}

#define BAR_ROWS 28                     /* the top bar has a clock: counted apart */

/* "save" keeps what the screen holds; "diff" counts the pixels that differ from it now. Unlike "check" this
 * works whichever way the frame was composed, also with a layer per window. */
static int screen_compare(bool save)
{
    static uint32_t *kept;              /* stays until the next start */
    int w, h;
    win_screen_pixels(&w, &h);
    size_t bytes = (size_t)w * h * 4;
    if (!vgpu_display_read) return 1;
    if (!kept && save) kept = screen_alloc(bytes);
    if (!kept) return 1;
    uint32_t *now = save ? kept : screen_alloc(bytes);
    if (!now) return 1;
    task_sleep(700);
    int r = vgpu_display_read(now) ? 1 : 0;
    if (!r && !save) {
        unsigned bar = 0, below = 0;
        for (size_t i = 0; i < (size_t)w * h; i++)
            if ((now[i] ^ kept[i]) & 0xffffff) *(i < (size_t)w * BAR_ROWS ? &bar : &below) += 1;
        printf("composer: %u pixels differ below the bar, %u in it\n", below, bar);
    }
    if (!save) screen_free(now, bytes);
    if (r) printf("composer: the screen cannot be read\n");
    return r;
}
#endif

APP_DEFINE(composer, "[status|reset|mode scene|mode windows|copy on|copy off|flip on|flip off|check|save|diff]",
           "composing on the GPU: state, forget failures, a layer per window from the next composer on",
           CMD_ROOT, 0)
{
    const char *what = argc > 1 ? argv[1] : "status";
    if (!strcmp(what, "mode")) {
        if (argc != 3 || (strcmp(argv[2], "scene") && strcmp(argv[2], "windows"))) return USAGE;
        enter();
        g.windows_wanted = !strcmp(argv[2], "windows");
        leave();
        return 0;
    }
#ifdef C3_TESTS
    if (!strcmp(what, "copy")) {                /* as on a screen that cannot read the composer's buffer */
        if (argc != 3 || (strcmp(argv[2], "on") && strcmp(argv[2], "off"))) return USAGE;
        enter();
        g.by_copy = !strcmp(argv[2], "on");
        leave();
        return 0;
    }
    if (!strcmp(what, "flip")) {                /* before a composer starts: as on a screen that flips to any pages */
        if (argc != 3 || (strcmp(argv[2], "on") && strcmp(argv[2], "off")) || g.open) return USAGE;
        flip_test_on = !strcmp(argv[2], "on");
        return 0;
    }
#endif
    if (argc > 2) return USAGE;
    if (!strcmp(what, "status")) {
        enter();
        printf("composer: mode %s for the next composer, %s for this one, %u frames with no room for the windows\n",
               g.windows_wanted ? "windows" : "scene", g.export && g.export->windows ? "windows" : "scene",
               (unsigned)g.room_full);
        printf("composer: buffer %u kB, %u resizes, %u px uploaded, %u px copied from windows and %u px composed per frame\n",
               g.export ? (unsigned)(g.export->bytes / 1024) : 0, (unsigned)g.resizes,
               g.frames ? (unsigned)(g.uploaded_px / g.frames) : 0, g.frames ? (unsigned)(g.copied_px / g.frames) : 0,
               g.frames ? (unsigned)(g.composed_px / g.frames) : 0);
        if (g.copies) printf("composer: %u frames copied to the screen by the kernel\n", (unsigned)g.copies);
#ifdef C3_TESTS
        if (ft.refused) printf("composer: %u CALLS OF THE TEST DISPLAY WERE WRONG\n", (unsigned)ft.refused);
#endif
        if (g.flips) printf("composer: %u frames shown by a flip, without a copy\n", (unsigned)g.flips);
        int buffers = 0;
        for (int i = 0; i < COMPOSE_GPU_MAX; i++) buffers += g.gpu[i].b.bo && !g.gpu[i].refused;
        printf("composer: GPU buffers of programs are %s, %d now\n",
               g.takes_gpu ? "read in place" : "copied", buffers);
        leave();
        if (g.frames)
            printf("composer: a frame reaches the screen after %u us on average, %u at most\n",
                   (unsigned)(g.total_us / g.frames), (unsigned)g.most_us);
        printf("composer: %s, %u frames, %u failures%s%s\n",
               g.open && g.late ? "late, the CPU draws" :
               g.open && !g.failed ? (g.shown || g.copied ? "composing" : "attached, the CPU draws") : "none, the CPU draws",
               (unsigned)g.frames, (unsigned)g.fails, g.why ? ", last: " : "", g.why ? g.why : "");
    } else if (!strcmp(what, "reset")) {
        enter();
        g.fails = 0;
        g.why = NULL;
        g.frames = g.copies = g.flips = g.room_full = g.resizes = 0;  /* the counters of a measurement */
        g.total_us = g.most_us = g.uploaded_px = g.composed_px = g.copied_px = 0;
        leave();
#ifdef C3_TESTS
    } else if (!strcmp(what, "check")) {
        int same = check_screen();
        printf("composer: the screen %s the display server's picture\n",
               same == 1 ? "shows" : same == 0 ? "DOES NOT show" : "cannot be compared with");
        return same != 1;
    } else if (!strcmp(what, "save") || !strcmp(what, "diff")) {
        return screen_compare(what[0] == 's');
#endif
    } else return USAGE;
    return 0;
}
