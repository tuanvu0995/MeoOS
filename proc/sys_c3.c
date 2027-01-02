/* MeoOS's own system calls (0x1000 and up): windows, clipboard, settings, launching apps, batching.
 *
 * Windows: the pixels of a window are pages that the display server and the app both map, so drawing and
 * showing a frame copies nothing. An app can only name windows it created itself (struct proc_wins). */
#include "winscale.h"
#include "privacy.h"
#include "../gui/instances.h"
#include "tz.h"
#include "proc.h"
#include "poll.h"
#include "session.h"
#include "vfs.h"
#include "shell.h"
#include "pathbuf.h"
#include "c3os.h"
#include "avatar.h"
#include "c3os_syscall.h"
#include "settings.h"
#include "win.h"
#include "gpu.h"
#include "appicon.h"
#include "pkg.h"
#include "clipboard.h"
#include "notify.h"
#include "update.h"
#include "monocypher.h"         /* crypto_wipe(): the tree's wipe that the compiler cannot remove */

uint64_t proc_mmap_find(struct proc *p, uint64_t len);
bool win_opts_valid(const struct win_opts *o);          /* gui/compositor.c */

/* ---- batching: many calls, one trap ---- */
static long sys_batch(struct proc *p, const uint64_t *a)
{
    uint64_t n = a[1];
    if (n > C3_BATCH_MAX) return -C3_E2BIG;
    for (uint64_t i = 0; i < n; i++) {
        struct c3_call c;
        uint64_t at = a[0] + i * sizeof(c);
        if (copy_from_user(p, &c, at, sizeof(c))) return -C3_EFAULT;
        if (c.nr == C3_batch || c.nr == SYS_exit || c.nr == SYS_exit_group) c.result = -C3_EINVAL;
        else c.result = syscall_call(p, c.nr, c.arg);
        if (copy_to_user(p, at + offsetof(struct c3_call, result), &c.result, sizeof(c.result))) return -C3_EFAULT;
        if (c.result < 0 && (c.flags & C3_BATCH_STOP)) return (long)i;
    }
    return (long)n;
}
SYSCALL(C3_batch, PERM_NONE, sys_batch);

/* ---- apps and terminal ---- */
static long sys_launch(struct proc *p, const uint64_t *a)
{
    char *line = kmalloc(CMDLINE_MAX);
    if (!line) return -C3_ENOMEM;
    long r = strncpy_from_user(p, line, a[0], CMDLINE_MAX);
    if (r >= 0) r = perm_check_launch(p, line);
    if (r >= 0) {
        int pid = win_launch(line);
        r = pid < 0 ? -C3_EAGAIN : pid;
    }
    kfree(line);
    return r;
}
SYSCALL(C3_launch, PERM_LAUNCH, sys_launch);

/* The apps of "All apps", for quick search. For system apps only, for the reason below. */
static long app_list(struct proc *p, const uint64_t *a, bool abi10)
{
    if (!p->is_system) return -C3_EACCES;
    if ((int)a[0] < 0) return -C3_EINVAL;
    struct win_app *app = kmalloc(sizeof(*app));
    if (!app) return -C3_ENOMEM;
    long r = win_app_list_at((int)a[0], app);
    size_t size = sizeof(*app);
    if (r == 1 && abi10) {                              /* its struct ends after APPICON_V2_BYTES of icon */
        size = offsetof(struct win_app, icon) + APPICON_V2_BYTES;
        if (app->icon_len > APPICON_V2_BYTES) {
            app->icon_len = 0;
            memset(app->icon, 0, APPICON_V2_BYTES);
        }
    }
    if (r == 1 && copy_to_user(p, a[1], app, size)) r = -C3_EFAULT;
    kfree(app);
    return r;
}
static long sys_app_list(struct proc *p, const uint64_t *a) { return app_list(p, a, false); }
static long sys_app_list_abi10(struct proc *p, const uint64_t *a) { return app_list(p, a, true); }
SYSCALL(C3_app_list, PERM_NONE, sys_app_list);
SYSCALL(C3_app_list_abi10, PERM_NONE, sys_app_list_abi10);

/* For offering only what can be started: the name of a system app or an installed one, never a path. For
 * system apps only: an app of another maker could list what is installed with it. */
static long sys_app_exists(struct proc *p, const uint64_t *a)
{
    if (!p->is_system) return -C3_EACCES;
    char name[64];
    PATH_BUF(path);
    if (!path) return -C3_ENOMEM;
    long r = strncpy_from_user(p, name, a[0], sizeof(name));
    if (r < 0) return r;
    return !strchr(name, '/') && proc_resolve(name, path, VPATH_MAX);
}
SYSCALL(C3_app_exists, PERM_NONE, sys_app_exists);

static long sys_set_tls(struct proc *p, const uint64_t *a)
{
    if (!user_tls_ok(a[0])) return -C3_EINVAL;
    irq_state_t f = arch_irq_save();    /* a task switch between the two would save the old register over the new value */
    uthread_current()->tls = a[0];
    arch_set_tls(uthread_current());
    arch_irq_restore(f);
    return 0;
}
SYSCALL(C3_set_tls, PERM_NONE, sys_set_tls);

/* The system log is shared by everybody, so an app cannot flood it: LOG_BURST lines at once, LOG_PER_S per
 * second after that (a token bucket in struct proc; a new process starts with a full one). System programs
 * are not limited, unless they restricted themselves. */
#define LOG_BURST 32
#define LOG_PER_S 8
static bool log_allowed(struct proc *p)
{
    if (p->is_system && !p->restrict_level) return true;
    uint32_t now = ticks;
    uint64_t gained = (uint64_t)(now - p->log_tick) * LOG_PER_S / TICK_HZ;
    if (gained >= p->log_used) { p->log_used = 0; p->log_tick = now; }
    else if (gained) { p->log_used -= (uint8_t)gained; p->log_tick += (uint32_t)(gained * TICK_HZ / LOG_PER_S); }
    if (p->log_used >= LOG_BURST) {
        if (p->log_dropped < 0xffff) p->log_dropped++;
        return false;
    }
    p->log_used++;
    return true;
}

/* One line in the system log, under the app id the loader gave the process (the app cannot choose it).
 * Control characters in the text become spaces, so one call is one line and cannot imitate another. */
static long sys_log(struct proc *p, const uint64_t *a)
{
    char text[200];
    size_t n = a[1] < sizeof(text) - 1 ? (size_t)a[1] : sizeof(text) - 1;
    if (copy_from_user(p, text, a[0], n)) return -C3_EFAULT;
    if (!log_allowed(p)) return 0;
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r')) n--;
    text[n] = 0;
    for (size_t i = 0; i < n; i++) if ((unsigned char)text[i] < 0x20 || text[i] == 0x7f) text[i] = ' ';
    if (p->log_dropped) {
        kprintf("[%s] %u log lines dropped (too many at once)\n", p->app_id, (unsigned)p->log_dropped);
        p->log_dropped = 0;
    }
    kprintf("[%s] %s\n", p->app_id, text);
    return 0;
}
SYSCALL(C3_log, PERM_NONE, sys_log);

static long sys_app_ctl(struct proc *p, const uint64_t *a)
{
    switch (a[0]) {
    case C3_APP_BACKGROUND:    app_background(); return 0;
    case C3_APP_IN_BACKGROUND: return app_in_background();
    case C3_APP_RAW:           app_raw(a[1] != 0); return 0;
    case C3_APP_KEY_PRESSED:   return key_pressed();
    case C3_APP_INPUT_ENDED:   return app_input_ended();
    default:                   return -C3_EINVAL;
    }
}
SYSCALL(C3_app_ctl, PERM_NONE, sys_app_ctl);

static long sys_getchar(struct proc *p, const uint64_t *a) { return getchar(); }
SYSCALL(C3_getchar, PERM_NONE, sys_getchar);

static long sys_time_format(struct proc *p, const uint64_t *a)
{
    char buf[64];
    int n = time_format(buf, sizeof(buf), (uint32_t)a[2], a[3] != 0);
    if (n < 0 || (uint64_t)n + 1 > a[1]) return -C3_ERANGE;
    return copy_to_user(p, a[0], buf, (size_t)n + 1) ? -C3_EFAULT : n;
}
SYSCALL(C3_time_format, PERM_NONE, sys_time_format);

/* The directory record of interface 1: struct vdirent with a name of 64 bytes. Programs that were built with it
 * give a buffer of records of this size, so C3_readdir keeps writing it. */
struct vdirent64 { char name[64]; uint64_t size; uint8_t type; uint16_t uid, gid, mode; };
_Static_assert(sizeof(struct vdirent64) == 80, "layout of programs built for interface 1");

/* A directory listing with sizes and modes in one call, instead of getdents64 plus a stat per entry */
static long list_dir(struct proc *p, const uint64_t *a, bool short_names)
{
    struct pfd *f = proc_fd(p, (int)a[0]);
    if (!f) return -C3_EBADF;
    if (f->kind == PFD_PASS) return -C3_EACCES;
    if (f->kind != PFD_DIR) return -C3_ENOTDIR;
    uint64_t n = 0, max = a[2] > 64 ? 64 : a[2], out = a[1];
    while (n < max) {
        struct vdirent de;
        memset(&de, 0, sizeof(de));     /* the whole record goes to the process: no kernel stack bytes behind the name */
        int r = vfs_readdir((int)(intptr_t)f->obj - 1, &de);
        if (r < 0) return n ? (long)n : r;
        if (r == 0) break;
        if (confine_hides(p, de.name)) continue;
        if (short_names) {
            struct vdirent64 d;
            if (strlen(de.name) >= sizeof(d.name)) continue;    /* it cannot be named: not listed, never cut */
            memset(&d, 0, sizeof(d));
            strlcpy(d.name, de.name, sizeof(d.name));
            d.size = de.size; d.type = de.type; d.uid = de.uid; d.gid = de.gid; d.mode = de.mode;
            if (copy_to_user(p, out, &d, sizeof(d))) return -C3_EFAULT;
            out += sizeof(d);
        } else {
            if (copy_to_user(p, out, &de, sizeof(de))) return -C3_EFAULT;
            out += sizeof(de);
        }
        n++;
    }
    return (long)n;
}

static long sys_readdir(struct proc *p, const uint64_t *a) { return list_dir(p, a, true); }
SYSCALL(C3_readdir, PERM_NONE, sys_readdir);
static long sys_readdir2(struct proc *p, const uint64_t *a) { return list_dir(p, a, false); }
SYSCALL(C3_readdir2, PERM_NONE, sys_readdir2);

/* ---- windows ---- */
/* The entry of window `id` (0: a free one) in the process's table, or NULL */
static struct proc_win *find_win(const struct proc *p, int id)
{
    for (const struct proc_wins *c = &p->wins; c; c = __atomic_load_n(&c->next, __ATOMIC_ACQUIRE))
        for (int i = 0; i < PROC_WIN_CHUNK; i++)
            if (c->w[i].id == id) return (struct proc_win *)&c->w[i];
    return NULL;
}

static struct proc_win *own_win(struct proc *p, int id) { return id > 0 ? find_win(p, id) : NULL; }

/* A free entry for a window about to be opened, in a new piece of the table when all are taken; NULL: no
 * memory. How many windows a process may have is the display server's decision, by memory. Called under the
 * memory lock. */
static struct proc_win *new_win(struct proc *p)
{
    struct proc_win *w = find_win(p, 0);
    if (w) return w;
    struct proc_wins *more = kmalloc_owner(sizeof(*more), OWNER_KERNEL), *last = &p->wins;
    if (!more) return NULL;
    memset(more, 0, sizeof(*more));
    while (last->next) last = last->next;
    __atomic_store_n(&last->next, more, __ATOMIC_RELEASE);      /* whoever reads it sees it filled in */
    return &more->w[0];
}

bool proc_owns_win(struct proc *p, int id) { return own_win(p, id) != NULL; }

bool proc_has_window(const struct proc *p)
{
    for (const struct proc_wins *c = &p->wins; c; c = __atomic_load_n(&c->next, __ATOMIC_ACQUIRE))
        for (int i = 0; i < PROC_WIN_CHUNK; i++)
            if (c->w[i].id > 0) return true;
    return false;
}

void proc_windows_free(struct proc *p)
{
    struct proc_wins *c = p->wins.next;
    memset(&p->wins, 0, sizeof(p->wins));       /* forgotten first, then freed: this may run again */
    while (c) {
        struct proc_wins *next = c->next;
        kfree(c);
        c = next;
    }
}

void proc_windows_close(struct proc *p)
{
    for (struct proc_wins *c = &p->wins; c; c = c->next)
        for (int i = 0; i < PROC_WIN_CHUNK; i++)
            if (c->w[i].id) win_close(c->w[i].id);
    proc_windows_free(p);
}

/* The display server allocates window pixels here so that they are whole pages */
void *win_px_alloc(size_t bytes) { return page_alloc((unsigned)(PAGE_ALIGN(bytes) / PAGE_SIZE)); }
void *win_px_try_alloc(size_t bytes) { return page_try_alloc((unsigned)(PAGE_ALIGN(bytes) / PAGE_SIZE)); }
void  win_px_free(void *px, size_t bytes) { page_free_n(px, (unsigned)(PAGE_ALIGN(bytes) / PAGE_SIZE)); }
/* One more reference on every page of a pixel buffer, for the process that is about to map it. All or
 * nothing: false if any page is not in use any more, and then no reference was taken. */
bool win_px_ref(void *px, size_t bytes)
{
    unsigned n = (unsigned)(PAGE_ALIGN(bytes) / PAGE_SIZE);
    for (unsigned i = 0; i < n; i++)
        if (!page_ref((uint8_t *)px + (size_t)i * PAGE_SIZE)) { page_free_n(px, i); return false; }
    return true;
}

/* Is page i of the mapping still the page that was put there? A program may unmap any of it, and map something
 * else at the address: an address alone says nothing. */
static bool page_ours(struct proc *p, const struct proc_px *m, uint32_t i)
{
    uint64_t va = m->va + (uint64_t)i * PAGE_SIZE;
    const struct vma *v = vma_find(p, va);
    return v && v->kind == VMA_SHARED && !v->ops
           && mm_lookup(&p->mem->mm, va, NULL) == (const uint8_t *)m->px + (size_t)i * PAGE_SIZE;
}

static bool intact(struct proc *p, const struct proc_px *m)
{
    uint32_t i = 0;
    while (i < m->pages && page_ours(p, m, i)) i++;
    return i == m->pages;
}

/* Unmap what is left of the mapping, and nothing else. False: no memory to split a range, and it stays. */
static bool unmap_px(struct proc *p, struct proc_px *m)
{
    for (uint32_t i = 0; m->va && i < m->pages; ) {
        if (!page_ours(p, m, i)) { i++; continue; }
        uint32_t end = i + 1;
        while (end < m->pages && page_ours(p, m, end)) end++;
        if (vma_remove(p, m->va + (uint64_t)i * PAGE_SIZE, m->va + (uint64_t)end * PAGE_SIZE)) return false;
        i = end;
    }
    m->va = 0;
    return true;
}

static void unmap_win(struct proc *p, struct proc_win *w)
{
    for (int i = 0; i < 3; i++) unmap_px(p, &w->map[i]);
    w->id = 0;
    w->drawing = NULL;
}

/* Unmap what is no buffer of the window any more; `keep`: but this one */
static void unmap_stale(struct proc *p, struct proc_win *w, const void *front, const void *back, const void *keep)
{
    for (int i = 0; i < 3; i++) {
        struct proc_px *e = &w->map[i];
        if (e->va && e->px != front && e->px != back && (!keep || e->px != keep)) unmap_px(p, e);
    }
}

/* Map a buffer of the window into the process (again after a resize: the display server has made new ones).
 * The old ones go with that, as win_surface() promises, with one exception: the back buffer the program was last
 * handed stays while only the front is fetched (`second` false), as a frame may still be being drawn into it. It
 * goes with the next call for the second buffer, and at once if the program's memory limit needs the room. The
 * pages are referenced by the process, so they stay valid for as long as it maps them. The references are taken
 * under the display server's lock (win_surface_ref(), win_back_ref()): the window cannot be destroyed, and its
 * pages freed, between reading the buffer's address and referencing it. Every exit path gives back the references
 * that did not end up in a mapping. */
static long map_pixels(struct proc *p, struct proc_win *w, const struct gfx_surface *s, uint64_t uout, bool second,
                       bool scaled)
{
    uint64_t bytes = PAGE_ALIGN((uint64_t)s->stride * (uint64_t)s->h * 4);
    unsigned pages = (unsigned)(bytes / PAGE_SIZE);
    const void *front, *back;
    win_buffers(w->id, &front, &back);
    unmap_stale(p, w, front, back, second ? NULL : w->drawing);
    struct proc_px *m = NULL, *spare = NULL;
    for (int i = 0; i < 3; i++) {
        struct proc_px *e = &w->map[i];
        if (e->va && e->px == s->px) {
            if (e->pages == pages && intact(p, e)) m = e;
            else unmap_px(p, e);            /* the program took some of it away: map it afresh */
        }
        if (!e->va) spare = e;
    }
    if (m) {
        page_free_n(s->px, pages);          /* already mapped: the mapping has its own references */
    } else {
        if (p->mem->mem_max && p->mem->mm.pages + pages > p->mem->mem_max)
            unmap_stale(p, w, front, back, NULL);
        for (int i = 0; i < 3 && !spare; i++)
            if (!w->map[i].va) spare = &w->map[i];
        for (int i = 0; i < 3 && !spare; i++)       /* resized again and again: one of the old ones goes */
            if (w->map[i].px != front && w->map[i].px != back && unmap_px(p, &w->map[i])) spare = &w->map[i];
        uint64_t va = spare ? proc_mmap_find(p, bytes) : 0;
        bool over = p->mem->mem_max && p->mem->mm.pages + pages > p->mem->mem_max;         /* its own limit */
        if (over || !va || !vma_add(p, va, va + bytes, VMA_SHARED, MM_R | MM_W)) {
            page_free_n(s->px, pages);
            return -C3_ENOMEM;
        }
        m = spare;
        m->va = va; m->pages = pages; m->px = s->px;
        for (uint64_t off = 0; off < bytes; off += PAGE_SIZE) {
            if (mm_map(&p->mem->mm, va + off, (uint8_t *)s->px + off, MM_R | MM_W)) {
                page_free_n((uint8_t *)s->px + off, (unsigned)((bytes - off) / PAGE_SIZE));      /* the pages not mapped */
                vma_remove(p, va, va + bytes);
                m->va = 0;
                return -C3_ENOMEM;
            }
        }
    }
    /* the logical client size is asked of the display server only for C3_win_surface_scaled */
    struct c3_surface_scaled out;
    memset(&out, 0, sizeof(out));           /* its tail padding is copied out too: no kernel stack in it */
    out.s = (struct c3_surface){ m->va, s->w, s->h, s->stride, w->id };
    out.scale = s->scale ? s->scale : 100;
    out.w = s->w;
    out.h = s->h;
    if (scaled && win_client_size(w->id, &out.w, &out.h)) return -C3_ENOENT;
    return copy_to_user(p, uout, &out, scaled ? sizeof(out) : sizeof(out.s));
}

/* The references on the pixels are taken first and handed to the mapping page by page: a task killed in
 * between would take them along. So the whole step is one section in which a kill waits. */
static long map_win_as(struct proc *p, struct proc_win *w, uint64_t uout, bool scaled)
{
    task_nokill_enter();
    struct gfx_surface s;
    long r = win_surface_ref(w->id, &s) ? -C3_ENOENT : map_pixels(p, w, &s, uout, false, scaled);
    task_nokill_leave();
    return r;
}

static long map_win(struct proc *p, struct proc_win *w, uint64_t uout) { return map_win_as(p, w, uout, false); }

/* The second buffer (win_buffer_add(), or win_back() with add false): its generation */
static long map_back(struct proc *p, int id, uint64_t uout, bool add)
{
    bool locked = proc_mm_lock(p);
    struct proc_win *w = own_win(p, id);        /* under the lock: a thread may be closing it */
    if (!w) { proc_mm_unlock(p, locked); return -C3_ENOENT; }
    task_nokill_enter();
    struct gfx_surface s;
    int gen = add ? win_buffer_add_ref(w->id, &s) : win_back_ref(w->id, &s);
    long r = gen == WIN_BUF_NOMEM ? -C3_ENOMEM : gen == WIN_BUF_BUSY ? -C3_EBUSY : gen <= 0 ? -C3_ENOENT
             : map_pixels(p, w, &s, uout, true, false);
    if (gen > 0 && !r) {
        w->drawing = s.px;
        win_back_taken(w->id);
    } else if (gen > 0 && add) win_buffer_abort(w->id);     /* no room for it in the process: not kept for nobody */
    task_nokill_leave();
    proc_mm_unlock(p, locked);
    return r ? r : gen;
}

/* A call that changes the window table or the mappings behind it: under the memory lock, so that two threads
 * cannot pick the same slot or unmap under each other (the display server never takes that lock) */
#define WIN_SYSCALL(name) \
    static long sys_##name(struct proc *p, const uint64_t *a) \
    { \
        bool locked = proc_mm_lock(p); \
        long r = name##_locked(p, a); \
        proc_mm_unlock(p, locked); \
        return r; \
    } \
    SYSCALL(C3_##name, PERM_NONE, sys_##name)

static long win_create_locked(struct proc *p, const uint64_t *a)
{
    char title[64];
    struct proc_win *slot;
    if (p->no_window) return -C3_EPERM;
    slot = new_win(p);
    if (!slot) return -C3_ENOMEM;
    long r = strncpy_from_user(p, title, a[0], sizeof(title));
    if (r == -C3_EFAULT) return r;
    int id = win_create(title, (int)a[1], (int)a[2]);
    if (id < 0) return -C3_EAGAIN;
    slot->id = id; memset(slot->map, 0, sizeof(slot->map)); slot->drawing = NULL;
    r = map_win(p, slot, a[3]);
    if (r) { unmap_win(p, slot); win_close(id); return r; }
    return id;
}
WIN_SYSCALL(win_create);

/* win_create_ex. Every byte of the options is read from the process exactly once, into u, and only that
 * copy is checked and used: first the part every version has, which holds the size, then the rest. What the
 * caller's struct does not have stays 0. The title is copied once as well, through the pointer in the copy. */
static long win_create_ex_locked(struct proc *p, const uint64_t *a)
{
    union { struct win_opts o; uint8_t raw[WIN_OPTS_MAX]; } u;
    char title[64];
    struct proc_win *slot;
    if (p->no_window) return -C3_EPERM;
    slot = new_win(p);
    if (!slot) return -C3_ENOMEM;
    memset(&u, 0, sizeof(u));
    if (copy_from_user(p, u.raw, a[0], WIN_OPTS_MIN)) return -C3_EFAULT;
    if (u.o.size < WIN_OPTS_MIN || u.o.size > WIN_OPTS_MAX) return -C3_EINVAL;
    if (u.o.size > WIN_OPTS_MIN && copy_from_user(p, u.raw + WIN_OPTS_MIN, a[0] + WIN_OPTS_MIN, u.o.size - WIN_OPTS_MIN))
        return -C3_EFAULT;
    title[0] = 0;
    if (u.o.title && strncpy_from_user(p, title, (uint64_t)(uintptr_t)u.o.title, sizeof(title)) == -C3_EFAULT)
        return -C3_EFAULT;
    u.o.title = title;
    if (!win_opts_valid(&u.o)) return -C3_EINVAL;
    /* A window without a title bar or without a chip, or over the whole screen, can pass for part of the system, and the bottom window
     * is the desktop: for its programs only */
    if ((u.o.flags & (WIN_F_FRAMELESS | WIN_F_NO_CHIP | WIN_F_BOTTOM | WIN_F_OVERLAY | WIN_F_COVER | WIN_F_FLOATING)) && !p->is_system) return -C3_EPERM;
    int id = win_create_ex(&u.o);
    if (id < 0) return -C3_EAGAIN;
    slot->id = id; memset(slot->map, 0, sizeof(slot->map)); slot->drawing = NULL;
    long r = map_win(p, slot, a[1]);
    if (r) { unmap_win(p, slot); win_close(id); return r; }
    return id;
}
WIN_SYSCALL(win_create_ex);

static long win_surface_locked(struct proc *p, const uint64_t *a)
{
    struct proc_win *w = own_win(p, (int)a[0]);
    return w ? map_win(p, w, a[1]) : -C3_ENOENT;
}
WIN_SYSCALL(win_surface);

static long win_surface_scaled_locked(struct proc *p, const uint64_t *a)
{
    struct proc_win *w = own_win(p, (int)a[0]);
    return w ? map_win_as(p, w, a[1], true) : -C3_ENOENT;
}
WIN_SYSCALL(win_surface_scaled);

/* Unpack the atlases of a size a program wants to draw a sample at */
static long sys_ui_scale_prepare(struct proc *p, const uint64_t *a)
{
    (void)p;
    return atlas_use((int)a[0]) ? 0 : -C3_ENOMEM;
}
SYSCALL(C3_ui_scale_prepare, PERM_NONE, sys_ui_scale_prepare);

/* A window coordinate or size from a process: kept small enough that sums of two cannot overflow */
static int coord(uint64_t v)
{
    int n = (int)v;
    return n < -32768 ? -32768 : n > 32767 ? 32767 : n;
}

/* win_gpu_attach, _present, _detach (include/win.h; docs/graphics/gpu-window-buffers.md) */
static long win_gpu_ctl(struct proc *p, int id, uint64_t op, uint64_t arg)
{
    if (op == 28) return win_gpu_detach(id, (int)arg) ? -C3_EINVAL : 0;
    if (!gpu_registered() || p->no_gpu) return -C3_ENODEV;
    if (op == 26) {
        struct win_gpu_buffer b;
        if (copy_from_user(p, &b, arg, sizeof(b))) return -C3_EFAULT;
        if (b.reserved) return -C3_EINVAL;
        struct gpu_bo *bo = gpu_bo_of_fd(p, b.fd);
        if (!bo) return -C3_EINVAL;
        /* what the CPU path can read too: it is always there as the way back */
        int r = WIN_BUF_GONE;
        if (b.format == WIN_GPU_XRGB8888 && !gpu_bo_set_cache(bo, GPU_CACHE_WB) && gpu_bo_page(bo, 0))
            r = win_gpu_attach(id, bo, &b);
        if (r < 0) gpu_bo_put(bo);
        return r >= 0 ? r : r == WIN_BUF_BUSY ? -C3_ENOSPC : r == WIN_BUF_BAD ? -C3_EINVAL : -C3_EOPNOTSUPP;
    }
    struct win_gpu_frame f;
    if (copy_from_user(p, &f, arg, sizeof(f))) return -C3_EFAULT;
    if (f.reserved || f.ncover > WIN_GPU_COVERS) return -C3_EINVAL;
    struct gpu_sync *fence = NULL;
    if (f.fence_fd >= 0 && !(fence = gpu_sync_get(p, f.fence_fd))) return -C3_EINVAL;
    int serial = win_gpu_present(id, &f, fence);
    return serial > 0 ? serial : serial == WIN_BUF_BUSY ? -C3_EBUSY : -C3_EINVAL;
}

static long sys_win_ctl(struct proc *p, const uint64_t *a)
{
    if (!own_win(p, (int)a[0])) return -C3_ENOENT;
    if (a[1] == 1) win_set_resizable((int)a[0]);
    else if (a[1] == 2) win_text_input((int)a[0], (int)a[2]);
    else if (a[1] == 3) return win_begin_move((int)a[0]) ? -C3_EINVAL : 0;
    else if (a[1] == 4) return win_resize((int)a[0], (int)a[2], (int)a[3]) ? -C3_ENOMEM : 0;
    else if (a[1] == 5) {
        struct win_rect r;
        if (win_get_rect((int)a[0], &r)) return -C3_ENOENT;
        if (copy_to_user(p, a[2], &r, sizeof(r))) return -C3_EFAULT;
        /* bit 0: minimized, bit 1: full screen; in this call, which a restricted player may make */
        return win_minimized((int)a[0]) | win_is_fullscreen((int)a[0]) << 1;
    }
    else if (a[1] == 6) return win_pointer_info((int)a[0]);
    else if (a[1] == 7) return win_set_trusted((int)a[0]) ? -C3_EPERM : 0;      /* system processes only */
    else if (a[1] == 8) {
        /* over a window of its own, or over the one its starter named (both system programs) */
        if (own_win(p, (int)a[2])) return win_set_over((int)a[0], (int)a[2]) ? -C3_EINVAL : 0;
        if (p->is_system && !p->restrict_level && p->over_win && (int)a[2] == p->over_win)
            return win_set_over_guest((int)a[0], p->over_win) ? -C3_EINVAL : 0;
        return -C3_ENOENT;
    }
    else if (a[1] == 9) {
        int r = win_raise((int)a[0]);
        return !r ? 0 : r == WIN_ERR_PERM ? -C3_EPERM : -C3_ENOENT;
    }
    else if (a[1] == 10) win_set_min_size((int)a[0], (int)a[2], (int)a[3]);
    else if (a[1] == 11) win_present_rect((int)a[0], coord(a[2]), coord(a[3]), coord(a[4]), coord(a[5]));
    else if (a[1] == 12) return win_minimized((int)a[0]);
    else if (a[1] == 13) {
        char text[WIN_HOLD_MAX];
        if (strncpy_from_user(p, text, a[2], sizeof(text)) == -C3_EFAULT) return -C3_EFAULT;   /* longer: cut */
        return win_hold_close((int)a[0], text) ? -C3_ENOENT : 0;
    }
    else if (a[1] == 14) return win_set_no_capture((int)a[0], a[2] != 0) ? -C3_ENOENT : 0;
    else if (a[1] == 15) return win_set_cursor((int)a[0], a[2] < WIN_CURSOR_COUNT ? (int)a[2] : -1) ? -C3_EINVAL : 0;
    else if (a[1] == 16) {                      /* it takes over a place of the top bar */
        if (!p->is_system) return -C3_EPERM;
        return win_set_recording((int)a[0], a[2] != 0) ? -C3_ENOENT : 0;
    }
    else if (a[1] == 17) return win_hide_pointer((int)a[0]) ? -C3_EINVAL : 0;       /* full screen only */
    else if (a[1] == 25) return win_set_pointer_lock((int)a[0], a[2] != 0);
    else if (a[1] == 18) return win_set_tabs_width((int)a[0], coord(a[2])) ? -C3_EINVAL : 0;
    else if (a[1] == 24) {          /* win_frame_taken: a[3] microseconds to wait for the answer at most */
        int r = win_frame_taken((int)a[0], (int)a[2], (uint32_t)(a[3] < 1000000 ? a[3] : 1000000));
        return r < 0 ? -C3_ENOENT : r;
    }
    else if (a[1] == 20) return map_back(p, (int)a[0], a[2], true);       /* win_buffer_add */
    else if (a[1] == 21) return map_back(p, (int)a[0], a[2], false);      /* win_back */
    else if (a[1] == 22) {          /* win_flip: the generation, and a struct win_rect of what differs */
        struct win_rect r;
        if (copy_from_user(p, &r, a[3], sizeof(r))) return -C3_EFAULT;
        int serial = win_flip((int)a[0], (int)a[2], coord((uint64_t)r.x), coord((uint64_t)r.y), coord((uint64_t)r.w),
                              coord((uint64_t)r.h));
        return serial < 0 ? -C3_EBUSY : serial;
    }
    else if (a[1] == 23) {
        bool locked = proc_mm_lock(p);
        int r = win_buffer_drop((int)a[0]);
        struct proc_win *w = own_win(p, (int)a[0]);
        if (!r && w) {
            /* the back buffer alone, also one a resize has taken: the old front stays mapped, and may still be
             * drawn into, until the program fetches the new surface */
            const void *front, *back, *gone = win_dropped_back(w->id);
            win_buffers(w->id, &front, &back);
            for (int i = 0; i < 3; i++)
                if (w->map[i].px == gone && w->map[i].px != front) unmap_px(p, &w->map[i]);
            w->drawing = NULL;
        }
        proc_mm_unlock(p, locked);
        return r == WIN_BUF_BUSY ? -C3_EBUSY : r ? -C3_ENOENT : 0;
    }
    else if (a[1] == 19) {          /* as 11, and ask for a frame answer: its serial */
        int r = win_request_frame((int)a[0], coord(a[2]), coord(a[3]), coord(a[4]), coord(a[5]));
        return r < 0 ? -C3_EBUSY : r;
    }
    else if (a[1] >= 26 && a[1] <= 28) return win_gpu_ctl(p, (int)a[0], a[1], a[2]);
    else return -C3_EINVAL;
    return 0;
}
SYSCALL(C3_win_ctl, PERM_NONE, sys_win_ctl);

/* ---- capture ---- */
_Static_assert(sizeof(struct win_capture_req) == 32 && sizeof(struct win_capture_target) == 76, "capture ABI");

static long capture_errno(int r)
{
    switch (r) {
    case WIN_CAP_NODISPLAY: return -C3_ENODEV;
    case WIN_CAP_DENIED:    return -C3_EACCES;
    case WIN_CAP_BUSY:      return -C3_EAGAIN;
    case WIN_CAP_LOCKED:    return -C3_EBUSY;
    case WIN_CAP_NOWIN:     return -C3_ENOENT;
    case WIN_CAP_SIZE:      return -C3_ERANGE;
    default:                return r < 0 ? -C3_EINVAL : r;
    }
}

/* The picture is taken into kernel memory first and copied out after the display server's lock is released: a
 * page of the process may fault, and the display server must never wait for an app. The buffer's size is
 * bounded by the screen before anything is allocated. */
static long sys_win_capture(struct proc *p, const uint64_t *a)
{
    struct win_capture_req req;
    struct win_capture_info info = { 0, 0 };
    int pitch = (int)a[2], w = (int)a[3], h = (int)a[4], sw = 0, sh = 0;
    if (copy_from_user(p, &req, a[0], sizeof(req))) return -C3_EFAULT;
    win_screen_pixels(&sw, &sh);
    uint32_t *px = NULL;
    if (a[1]) {
        if (w < 1 || h < 1 || w > sw || h > sh || pitch < w * 4 || (pitch & 3)) return -C3_EINVAL;
        if (!(px = kmalloc((size_t)w * (size_t)h * 4))) return -C3_ENOMEM;
    } else if (w || h) return -C3_EINVAL;
    int r = win_capture(&req, px, px ? w * 4 : 0, w, h, &info);
    long ret = capture_errno(r);
    if (a[5] && copy_to_user(p, a[5], &info, sizeof(info))) ret = -C3_EFAULT;
    for (int y = 0; px && !ret && y < h; y++)
        if (copy_to_user(p, a[1] + (uint64_t)y * (uint64_t)pitch, px + (size_t)y * (size_t)w, (size_t)w * 4)) ret = -C3_EFAULT;
    if (px && !ret && !p->is_system) {          /* the sign in the top bar, for as long as privacy.h holds it */
        privacy_begin(PRIV_SCREEN, p->app_id, current_task->uid);
        privacy_end(PRIV_SCREEN, p->app_id, current_task->uid);
    }
    if (px) kfree(px);
    return ret;
}
SYSCALL(C3_win_capture, PERM_SCREEN, sys_win_capture);

static long sys_win_capture_targets(struct proc *p, const uint64_t *a)
{
    int max = (int)a[1];
    if (max < 0) return -C3_EINVAL;
    int total = win_capture_targets(NULL, 0);
    if (total < 0) return capture_errno(total);
    if (!max) return total;                             /* only how many there are (include/win.h) */
    if (max > total) max = total;
    if (!max) return 0;
    struct win_capture_target *t = kmalloc((size_t)max * sizeof(*t));
    if (!t) return -C3_ENOMEM;
    int n = win_capture_targets(t, max);
    long ret = n < 0 ? capture_errno(n) : n;
    if (n > 0 && copy_to_user(p, a[0], t, (size_t)n * sizeof(*t))) ret = -C3_EFAULT;
    kfree(t);
    return ret;
}
SYSCALL(C3_win_capture_targets, PERM_SCREEN, sys_win_capture_targets);

/* Every rule of entering is checked by the display server, for players and the unrestricted alike */
static long sys_win_set_fullscreen(struct proc *p, const uint64_t *a)
{
    return own_win(p, (int)a[0]) ? win_set_fullscreen((int)a[0], a[1] != 0) : -C3_ENOENT;
}
SYSCALL(C3_win_set_fullscreen, PERM_NONE, sys_win_set_fullscreen);

static long sys_win_work_area(struct proc *p, const uint64_t *a)
{
    struct win_rect r;
    win_work_area(&r);
    return copy_to_user(p, a[0], &r, sizeof(r)) ? -C3_EFAULT : 0;
}
SYSCALL(C3_win_work_area, PERM_NONE, sys_win_work_area);

static long sys_win_take_open(struct proc *p, const uint64_t *a)
{
    char *text = kmalloc(INST_ARG_MAX);
    if (!text) return -C3_ENOMEM;
    long r = 0;
    int n = win_take_open(text, INST_ARG_MAX);
    if (n <= 0) r = n ? -C3_ERANGE : 0;
    else {
        /* the argument and the caller's directory. One that does not fit the program's buffer is dropped: a
         * program built for paths of 127 bytes would otherwise never get what was queued behind it */
        size_t both = (size_t)n + 1 + strlen(text + n + 1) + 1;
        r = both > a[1] ? -C3_ERANGE : copy_to_user(p, a[0], text, both) ? -C3_EFAULT : n;
    }
    kfree(text);
    return r;
}
SYSCALL(C3_win_take_open, PERM_NONE, sys_win_take_open);

static long sys_win_set_document(struct proc *p, const uint64_t *a)
{
    PATH_BUF(path);
    if (!own_win(p, (int)a[0])) return -C3_ENOENT;
    if (!path) return -C3_ENOMEM;
    long r = strncpy_from_user(p, path, a[1], VPATH_MAX);
    if (r < 0) return r;
    return win_set_document((int)a[0], path) ? -C3_ENOENT : 0;
}
SYSCALL(C3_win_set_document, PERM_NONE, sys_win_set_document);

/* The list of open windows (include/win.h). The gate has checked "windows"; nothing here runs under the
 * display server's lock but the copy of the records, so names and icons are looked up afterwards. */
static long sys_win_list(struct proc *p, const uint64_t *a)
{
    if ((int)a[1] < 0) return -C3_EINVAL;
    int uid = current_task->uid;
    struct win_watch watch = { perm_windows_ref(p), p->app_id };
    int total = win_views(uid, NULL, 0, &watch);
    if (!a[1]) return total;                        /* only how many there are (include/win.h) */
    int max = (int)a[1] < total ? (int)a[1] : total;
    if (!max) return 0;
    struct win_view *views = kmalloc((size_t)max * sizeof(*views));
    struct pkg_info *info = kmalloc(sizeof(*info));
    long n = -C3_ENOMEM;
    if (views && info) {
        n = win_views(uid, views, max, &watch);
        bool known = false;
        for (int i = 0; i < n; i++) {
            const struct win_view *v = &views[i];
            struct win_list_item item = { .id = v->id, .active = v->active, .minimized = v->minimized,
                                          .x = v->x, .y = v->y, .w = v->w, .h = v->h };
            strlcpy(item.app_id, v->app, sizeof(item.app_id));
            /* many windows of one app in a row: its name is looked up once */
            if (!i || strcmp(v->app, views[i - 1].app)) known = pkg_info(v->app, info) == PKG_OK && info->name[0];
            strlcpy(item.app_name, known ? info->name : v->app, sizeof(item.app_name));
            if (copy_to_user(p, a[0] + (uint64_t)i * sizeof(item), &item, sizeof(item))) { n = -C3_EFAULT; break; }
        }
    }
    kfree(views);
    kfree(info);
    return n;
}
SYSCALL(C3_win_list, PERM_WINDOWS, sys_win_list);

static long sys_win_list_icon(struct proc *p, const uint64_t *a)
{
    if ((int)a[2] < 0) return -C3_EINVAL;
    char app[32];
    uint8_t *icon = kmalloc(APPICON_BYTES);
    long r = -C3_ENOMEM;
    if (icon) {
        if (!win_view_app(current_task->uid, (int)a[0], app, sizeof(app)) || pkg_icon(app, icon) != PKG_OK) r = -C3_ENOENT;
        else {                                          /* as many bytes as its format has */
            int n = (int)appicon_length(icon);
            r = (int)a[2] < n ? -C3_ERANGE : copy_to_user(p, a[1], icon, (size_t)n) ? -C3_EFAULT : n;
        }
    }
    kfree(icon);
    return r;
}
SYSCALL(C3_win_list_icon, PERM_WINDOWS, sys_win_list_icon);

/* A thumbnail needs "windows" as well: the gate checks the permission of its own, this checks the other. */
static long sys_win_thumbnail(struct proc *p, const uint64_t *a)
{
    if (perm_check(p, PERM_WINDOWS)) return -C3_EACCES;
    if ((int)a[2] < 0) return -C3_EINVAL;
    uint32_t *pixels = kmalloc(WIN_THUMB_BYTES);
    if (!pixels) return -C3_ENOMEM;
    int size[2];
    long r = win_picture(current_task->uid, (int)a[0], pixels, &size[0], &size[1]);
    if (r) r = r == WIN_THUMB_LATER ? -C3_EAGAIN : -C3_ENOENT;
    else if ((int)a[2] < size[0] * size[1] * 4) r = -C3_ERANGE;
    else if (copy_to_user(p, a[1], pixels, (size_t)size[0] * size[1] * 4) || copy_to_user(p, a[3], size, sizeof(size)))
        r = -C3_EFAULT;
    kfree(pixels);
    return r;
}
SYSCALL(C3_win_thumbnail, PERM_WINDOW_THUMBNAILS, sys_win_thumbnail);

static long win_close_locked(struct proc *p, const uint64_t *a)
{
    struct proc_win *w = own_win(p, (int)a[0]);
    if (!w) return -C3_ENOENT;
    int id = w->id;
    unmap_win(p, w);
    win_close(id);
    return 0;
}
WIN_SYSCALL(win_close);

static long sys_win_present(struct proc *p, const uint64_t *a)
{
    if (!own_win(p, (int)a[0])) return -C3_ENOENT;
    win_present((int)a[0]);
    return 0;
}
SYSCALL(C3_win_present, PERM_NONE, sys_win_present);

/* Show the frame (flags bit 0), wait for input and hand over everything that is queued: one trap per
 * turn of an app's event loop. Returns the number of events, 0 on timeout, -ENOENT when the window is gone. */
static long sys_win_wait(struct proc *p, const uint64_t *a)
{
    int id = (int)a[0];
    uint64_t max = a[2] > 32 ? 32 : a[2];
    if (!own_win(p, id)) return -C3_ENOENT;
    if (a[4] & 1) win_present(id);
    if (!max) return 0;
    struct win_event ev[32];
    uint64_t n = 1;
    long ret;
    int r = a[3] ? win_wait(id, &ev[0], (uint32_t)a[3]) : win_poll(id, &ev[0]);     /* timeout 0: only look */
    if (r < 0) ret = -C3_ENOENT;
    else if (r == 0) ret = 0;
    else {
        while (n < max && win_poll(id, &ev[n]) == 1) n++;
        ret = copy_to_user(p, a[1], ev, n * sizeof(ev[0])) ? -C3_EFAULT : (long)n;
    }
    crypto_wipe(ev, n * sizeof(ev[0]));     /* typed keys (a password) do not stay on the kernel stack */
    return ret;
}
SYSCALL(C3_win_wait, PERM_NONE, sys_win_wait);

/* The descriptor of C3_win_fd stands for all windows of the process: readable while one has an event queued,
 * or has gone without the process closing it (win_wait then says so). */
static unsigned windows_poll(void *obj)
{
    struct proc *p = obj;
    for (const struct proc_wins *c = &p->wins; c; c = __atomic_load_n(&c->next, __ATOMIC_ACQUIRE))
        for (int i = 0; i < PROC_WIN_CHUNK; i++)
            if (c->w[i].id && win_pending(c->w[i].id)) return POLLIN;
    return 0;
}

static const struct fdops windows_ops = { .poll = windows_poll };

static long sys_win_fd(struct proc *p, const uint64_t *a) { return proc_fd_install(p, &windows_ops, p); }
SYSCALL(C3_win_fd, PERM_NONE, sys_win_fd);

/* win_wait_any: own windows only. What the library already holds of a window's events is its own business. */
static long sys_win_wait_any(struct proc *p, const uint64_t *a)
{
    int few[8], *ids = few;
    uint64_t n = a[1];
    if (!n || n > WIN_WAIT_ANY_MAX) return -C3_EINVAL;
    if (n > sizeof(few) / sizeof(few[0]) && !(ids = kmalloc(n * sizeof(*ids)))) return -C3_ENOMEM;
    long ret = copy_from_user(p, ids, a[0], n * sizeof(ids[0])) ? -C3_EFAULT : 0;
    for (uint64_t i = 0; !ret && i < n; i++) if (!own_win(p, ids[i])) ret = -C3_ENOENT;
    if (!ret) {
        int r = win_wait_any(ids, (int)n, (uint32_t)a[2]);
        ret = r < 0 ? -C3_EINVAL : r;
    }
    if (ids != few) kfree(ids);
    return ret;
}
SYSCALL(C3_win_wait_any, PERM_NONE, sys_win_wait_any);

static long sys_win_set_title(struct proc *p, const uint64_t *a)
{
    char title[64];
    if (!own_win(p, (int)a[0])) return -C3_ENOENT;
    if (strncpy_from_user(p, title, a[1], sizeof(title)) == -C3_EFAULT) return -C3_EFAULT;
    win_set_title((int)a[0], title);
    return 0;
}
SYSCALL(C3_win_set_title, PERM_NONE, sys_win_set_title);

static long sys_win_set_menus(struct proc *p, const uint64_t *a)
{
    if (!own_win(p, (int)a[0])) return -C3_ENOENT;
    char *spec = kmalloc(4096);
    if (!spec) return -C3_ENOMEM;
    long r = strncpy_from_user(p, spec, a[1], 4096);
    if (r >= 0) win_set_menus((int)a[0], spec);
    kfree(spec);
    return r < 0 ? r : 0;
}
SYSCALL(C3_win_set_menus, PERM_NONE, sys_win_set_menus);

/* The clipboard (include/clipboard.h). The display server lets only the app with the focused window use it. */
static long sys_clip_set(struct proc *p, const uint64_t *a)
{
    if (a[1] > CLIP_MAX) return -C3_E2BIG;
    size_t n = (size_t)a[1];
    char *buf = kmalloc(n + 1);
    if (!buf) return -C3_ENOMEM;
    long r = copy_from_user(p, buf, a[0], n);
    if (!r && win_clip_set(buf, (int)n)) r = -C3_EACCES;
    crypto_wipe(buf, n);                                /* copied text does not stay in freed kernel memory */
    kfree(buf);
    return r;
}
SYSCALL(C3_clip_set, PERM_NONE, sys_clip_set);

static long sys_clip_set_secret(struct proc *p, const uint64_t *a)
{
    if (a[1] > CLIP_MAX) return -C3_E2BIG;
    size_t n = (size_t)a[1];
    char *buf = kmalloc(n + 1);
    if (!buf) return -C3_ENOMEM;
    long r = copy_from_user(p, buf, a[0], n);
    if (!r && win_clip_set_secret(buf, (int)n, (uint32_t)a[2])) r = -C3_EACCES;
    crypto_wipe(buf, n);                                /* a secret does not stay in freed kernel memory */
    kfree(buf);
    return r;
}
SYSCALL(C3_clip_set_secret, PERM_NONE, sys_clip_set_secret);

static long sys_clip_clear_own(struct proc *p, const uint64_t *a) { return win_clip_clear_own(); }
SYSCALL(C3_clip_clear_own, PERM_NONE, sys_clip_clear_own);

/* May p read the clipboard now? A paste the user just made needs no permission (docs/security/sandbox-design.md,
 * "Paste"); anything else is the app's own reading and needs "clipboard". A masked or restricted process gets
 * nothing from a paste. *by_paste: the paste is what allowed it, and *serial is the pasted content. */
static int clip_may_read(struct proc *p, bool use, bool *by_paste, uint32_t *serial)
{
    *by_paste = !p->is_system && !p->deny && !p->restrict_level && win_clip_pasted(use, serial);
    return *by_paste ? 0 : perm_check(p, PERM_CLIPBOARD);
}

static long sys_clip_get(struct proc *p, const uint64_t *a)
{
    bool pasted;
    uint32_t serial = 0;
    int allowed = clip_may_read(p, true, &pasted, &serial);
    if (allowed < 0) return allowed;
    size_t max = a[1] > CLIP_MAX ? CLIP_MAX : (size_t)a[1];
    char *buf = kmalloc(max + 1);
    if (!buf) return -C3_ENOMEM;
    int n = win_clip_get(buf, (int)max);
    /* the paste was for one content: what replaced it in the meantime is not handed out */
    long r = n < 0 || (pasted && clip_serial() != serial) ? -C3_EACCES : copy_to_user(p, a[0], buf, (size_t)n);
    if (n > 0) crypto_wipe(buf, (size_t)n);
    kfree(buf);
    return r ? r : n;
}
SYSCALL(C3_clip_get, PERM_NONE, sys_clip_get);

static long sys_clip_size(struct proc *p, const uint64_t *a)
{
    bool pasted;
    uint32_t serial = 0;
    int allowed = clip_may_read(p, false, &pasted, &serial);
    if (allowed < 0) return allowed;
    int n = win_clip_size();
    /* as in sys_clip_get: not even the size of what replaced the pasted content */
    return n < 0 || (pasted && clip_serial() != serial) ? -C3_EACCES : n;
}
SYSCALL(C3_clip_size, PERM_NONE, sys_clip_size);

/* Only whether there is text, so that a menu can enable "Paste" without asking anybody */
static long sys_clip_has(struct proc *p, const uint64_t *a)
{
    int n = win_clip_has();
    return n < 0 ? -C3_EACCES : n;
}
SYSCALL(C3_clip_has, PERM_NONE, sys_clip_has);

/* A notification under the app's name (include/notify.h). The texts are cut to their maximum lengths; a kind
 * the kernel does not know counts as info. */
static long sys_notify_post(struct proc *p, const uint64_t *a)
{
    char title[NOTIFY_TITLE_MAX + 1], body[NOTIFY_BODY_MAX + 1];
    size_t tn = a[1] < NOTIFY_TITLE_MAX ? (size_t)a[1] : NOTIFY_TITLE_MAX;
    size_t bn = a[3] < NOTIFY_BODY_MAX ? (size_t)a[3] : NOTIFY_BODY_MAX;
    if (copy_from_user(p, title, a[0], tn) || copy_from_user(p, body, a[2], bn)) return -C3_EFAULT;
    /* The identity is what the loader set: the id, and whether the program came from the system image. The task
     * name comes from the command line that started it and could be the name of another app, and the id alone
     * could be one that the system posts under ("system"). */
    char name[NOTIFY_APP_MAX];
    strlcpy(name, p->app_id, sizeof(name));             /* as much of the id as a notification's name holds */
    title[tn] = 0;
    body[bn] = 0;
    return notify_post_as(name, p->is_system, a[4] < NOTIFY_KINDS ? (int)a[4] : NOTIFY_INFO, title, body);
}
SYSCALL(C3_notify_post, PERM_NOTIFY, sys_notify_post);

/* The notification history and the per-app mute switches (System Settings) */
static long sys_notify_ctl(struct proc *p, const uint64_t *a)
{
    char app[NOTIFY_APP_MAX];
    struct notify_item item;
    long r;
    if (a[0] == C3_NOTIFY_GET) {
        if (!p->is_system && (r = perm_check(p, PERM_SYSTEM)) < 0) return r;
        if (!notify_get((int)a[1], &item)) return 0;        /* the store clears a record before it fills it */
        return copy_to_user(p, a[2], &item, sizeof(item)) ? -C3_EFAULT : 1;
    }
    app[0] = 0;                                         /* no name (NULL, not read) or an empty one: the caller */
    if (a[1] && (r = strncpy_from_user(p, app, a[1], sizeof(app))) < 0) return r;
    bool system = a[0] == C3_NOTIFY_MUTED ? a[2] != 0 : a[3] != 0;     /* whose name it is: the system's or an app's */
    if (a[0] == C3_NOTIFY_MUTED && !app[0]) {           /* the identity its notifications are filed under */
        strlcpy(app, p->app_id, sizeof(app));
        system = p->is_system;
    }
    if (!app[0]) return -C3_EINVAL;
    if (a[0] == C3_NOTIFY_MUTED) {                      /* an app learns this about itself only */
        bool other = system || strncmp(app, p->app_id, NOTIFY_APP_MAX - 1);         /* its notifications' name */
        if (!p->is_system && other && (r = perm_check(p, PERM_SYSTEM)) < 0) return r;
        return notify_muted(app, system);
    }
    if (a[0] != C3_NOTIFY_SET_MUTED) return -C3_EINVAL;
    if (!p->is_system) {                                /* the switch is a settings key: that key's rules */
        char key[sizeof("notify.mute.") + NOTIFY_APP_MAX];
        notify_mute_key(key, sizeof(key), app, system);
        if ((r = perm_check(p, PERM_SETTINGS_WRITE)) < 0 || (r = perm_check_setting(p, key, true)) < 0) return r;
    }
    return notify_set_muted(app, system, a[2] != 0) ? -C3_EINVAL : 0;
}
SYSCALL(C3_notify_ctl, PERM_NONE, sys_notify_ctl);

/* Who may restart or switch off: root, and the user at the screen while the session is unlocked. (The call
 * itself is for system apps: PERM_SYSTEM.) */
static bool may_power(void)
{
    return !current_task->uid || (session_state() == SESSION_ACTIVE && session_uid() == (int)current_task->uid);
}

/* Software Update (include/update.h). Installing and restarting are for system apps only. An installation
 * also needs an administrator's consent, which update_apply_start() uses up itself. */
static long sys_update(struct proc *p, const uint64_t *a)
{
    struct update_info info;
    struct update_progress prog;
    PATH_BUF(path);
    long r;
    if (!path) return -C3_ENOMEM;
    switch (a[0]) {
    case C3_UPDATE_INFO:
        update_get_info(&info);
        return copy_to_user(p, a[1], &info, sizeof(info)) ? -C3_EFAULT : 0;
    case C3_UPDATE_PROGRESS:
        update_get_progress(&prog);
        return copy_to_user(p, a[1], &prog, sizeof(prog)) ? -C3_EFAULT : 0;
    case C3_UPDATE_APPLY:
        if (!p->is_system) return -C3_EACCES;
        if ((r = user_path(p, a[1], path, PERM_ACC_READ, PATH_AS_WRITTEN)) < 0) return r;
        return update_apply_start(path);
    case C3_UPDATE_RESTART:
        if (!p->is_system) return -C3_EACCES;
        if (!may_power()) return -C3_EPERM;
        return update_restart();
    default:
        return -C3_EINVAL;
    }
}
SYSCALL(C3_update, PERM_NONE, sys_update);

/* ---- settings ----
 * System apps use every key. For any other process each key is put to the sandbox (perm_check_setting; which
 * keys an app may read or write is decided there, not here), for reading as well as writing, and always on the
 * kernel's copy of the key. The check comes before the key is looked up, so a refusal says nothing about
 * whether the key exists. Writing needs the settings-write permission in addition. */
static long setting_ok(struct proc *p, const char *key, bool write)
{
    return p->is_system ? 0 : perm_check_setting(p, key, write);
}

static long sys_setting_get_int(struct proc *p, const uint64_t *a)
{
    char key[SETTINGS_KEY_MAX];
    long r = strncpy_from_user(p, key, a[0], sizeof(key));
    if (r >= 0) r = setting_ok(p, key, false);
    if (r < 0) return r;
    int v = setting_get_int(key, (int)a[1]);
    return copy_to_user(p, a[2], &v, sizeof(v));        /* by reference: any value, negative ones too, is valid */
}
SYSCALL(C3_setting_get_int, PERM_NONE, sys_setting_get_int);

static long sys_setting_get_str(struct proc *p, const uint64_t *a)
{
    char key[SETTINGS_KEY_MAX], val[256];
    long r = strncpy_from_user(p, key, a[0], sizeof(key));
    if (r >= 0) r = setting_ok(p, key, false);
    if (r < 0) return r;
    int n = setting_get_str(key, val, sizeof(val));
    if (n < 0) return -C3_ENOENT;
    r = (uint64_t)n + 1 > a[2] ? -C3_ERANGE : copy_to_user(p, a[1], val, (size_t)n + 1) ? -C3_EFAULT : n;
    crypto_wipe(val, sizeof(val));                      /* a setting may be a secret (a network key) */
    return r;
}
SYSCALL(C3_setting_get_str, PERM_NONE, sys_setting_get_str);

static long sys_setting_set_int(struct proc *p, const uint64_t *a)
{
    char key[SETTINGS_KEY_MAX];
    long r = strncpy_from_user(p, key, a[0], sizeof(key));
    if (r >= 0) r = setting_ok(p, key, true);
    return r < 0 ? r : setting_set_int(key, (int)a[1]) ? -C3_EINVAL : 0;
}
SYSCALL(C3_setting_set_int, PERM_SETTINGS_WRITE, sys_setting_set_int);

static long sys_setting_set_str(struct proc *p, const uint64_t *a)
{
    char key[SETTINGS_KEY_MAX], val[256];
    long r = strncpy_from_user(p, key, a[0], sizeof(key));
    if (r >= 0) r = setting_ok(p, key, true);
    if (r >= 0) r = strncpy_from_user(p, val, a[1], sizeof(val));
    if (r >= 0) r = setting_set_str(key, val) ? -C3_EINVAL : 0;
    crypto_wipe(val, sizeof(val));
    return r;
}
SYSCALL(C3_setting_set_str, PERM_SETTINGS_WRITE, sys_setting_set_str);

/* The index-th key that the caller may read: an enumeration never shows the name of a key it is refused */
static long setting_list(struct proc *p, uint64_t index, uint64_t uout, uint64_t max)
{
    char key[64];
    uint64_t seen = 0;
    for (int i = 0; settings_list(i, key, sizeof(key)) == 0; i++) {
        if (setting_ok(p, key, false) < 0 || seen++ != index) continue;
        size_t n = strlen(key) + 1;
        if (n > max) return -C3_ERANGE;
        return copy_to_user(p, uout, key, n) ? -C3_EFAULT : 0;
    }
    return -C3_ENOENT;
}

static long sys_settings_ctl(struct proc *p, const uint64_t *a)
{
    long r;
    switch (a[0]) {
    case 0:                                             /* write the registry to the disk now */
        if (!p->is_system && (r = perm_check(p, PERM_SETTINGS_WRITE)) < 0) return r;
        settings_flush();
        return 0;
    case 1:                                             /* everything back to its default: not for an app */
        if (!p->is_system && (r = perm_check(p, PERM_SYSTEM)) < 0) return r;
        settings_reset();
        return 0;
    case 2:                                             /* (2, index, char *key, max): enumerate */
        return setting_list(p, a[1], a[2], a[3]);
    default:
        return -C3_EINVAL;
    }
}
SYSCALL(C3_settings_ctl, PERM_NONE, sys_settings_ctl);

static long sys_setting_changed(struct proc *p, const uint64_t *a)
{
    char key[SETTINGS_KEY_MAX];
    long r = strncpy_from_user(p, key, a[0], sizeof(key));
    if (r >= 0) r = setting_ok(p, key, false);
    return r < 0 ? r : (long)setting_changed(key);
}
SYSCALL(C3_setting_changed, PERM_NONE, sys_setting_changed);

/* ---- system management ---- */
int  sys_set_time_local(const char *text);
int  sys_user_add(const char *name);
int  user_set_password(const char *name, const char *password);
int  sys_user_delete(const char *name, int delete_secrets);
int  user_set_admin(const char *name, bool on);
int  user_create(const char *name, const char *password, bool admin);
int  user_set_full_name(const char *name, const char *full);
int  user_set_autologin(const char *name, bool on);
int  user_set_picture(const char *name, int id);
int  user_set_picture_image(const char *name, const uint32_t *pixels);
int  user_change_password(const char *name, const char *old_password, const char *new_password);
void crypto_wipe(void *secret, size_t size);        /* third_party/monocypher */

static long account_result(int r) { return r >= 0 ? 0 : r == VE_ACCES ? -C3_EPERM : -C3_EINVAL; }

static long sys_sys_ctl(struct proc *p, const uint64_t *a)
{
    char s1[64], s2[64];
    long r;
    switch (a[0]) {
    case C3_SYS_SET_TIME_LOCAL:
        if ((r = strncpy_from_user(p, s1, a[1], sizeof(s1))) < 0) return r;
        return sys_set_time_local(s1) ? -C3_EINVAL : 0;
    /* who may change accounts is decided in kernel/users.c: a process needs an administrator's consent */
    case C3_SYS_USER_ADD:
        if ((r = strncpy_from_user(p, s1, a[1], sizeof(s1))) < 0) return r;
        r = sys_user_add(s1);
        return account_result((int)r);
    case C3_SYS_USER_DELETE:
        if ((r = strncpy_from_user(p, s1, a[1], sizeof(s1))) < 0) return r;
        return account_result(sys_user_delete(s1, a[2] != 0));
    case C3_SYS_USER_ADMIN:
        if ((r = strncpy_from_user(p, s1, a[1], sizeof(s1))) < 0) return r;
        return account_result(user_set_admin(s1, a[2] != 0));
    case C3_SYS_USER_CREATE:
        if ((r = strncpy_from_user(p, s1, a[1], sizeof(s1))) < 0) return r;
        r = strncpy_from_user(p, s2, a[2], sizeof(s2));
        if (r >= 0) r = account_result(user_create(s1, s2, a[3] != 0));
        crypto_wipe(s2, sizeof(s2));
        return r;
    case C3_SYS_USER_FULL_NAME:
        if ((r = strncpy_from_user(p, s1, a[1], sizeof(s1))) < 0) return r;
        if ((r = strncpy_from_user(p, s2, a[2], sizeof(s2))) < 0) return r;
        return account_result(user_set_full_name(s1, s2));
    case C3_SYS_USER_AUTOLOGIN:
        if ((r = strncpy_from_user(p, s1, a[1], sizeof(s1))) < 0) return r;
        return account_result(user_set_autologin(s1, a[2] != 0));
    case C3_SYS_USER_PICTURE_IMAGE: {
        if ((r = strncpy_from_user(p, s1, a[1], sizeof(s1))) < 0) return r;
        uint32_t *pixels = kmalloc(AVATAR_OWN_BYTES);
        if (!pixels) return -C3_ENOMEM;
        r = copy_from_user(p, pixels, a[2], AVATAR_OWN_BYTES) ? -C3_EFAULT : account_result(user_set_picture_image(s1, pixels));
        kfree(pixels);
        return r;
    }
    case C3_SYS_USER_PICTURE:
        if ((r = strncpy_from_user(p, s1, a[1], sizeof(s1))) < 0) return r;
        return account_result(user_set_picture(s1, (int)a[2]));
    case C3_SYS_USER_PASSWORD:
        if ((r = strncpy_from_user(p, s1, a[1], sizeof(s1))) < 0) return r;
        r = strncpy_from_user(p, s2, a[2], sizeof(s2));
        /* as user_set_password(), and the session hears of it */
        if (r >= 0) r = account_result(user_change_password(s1, NULL, s2));
        crypto_wipe(s2, sizeof(s2));                    /* the password leaves the kernel stack */
        return r;
    case C3_SYS_TZ_RELOAD:
        time_zone_reload();
        return 0;
    case C3_SYS_TIME_SYNC:
        if (a[1]) time_sync_now();
        return time_sync_state();
    case C3_SYS_TIME_SERVER:
        if ((r = strncpy_from_user(p, s1, a[1], sizeof(s1))) < 0) return r;
        return time_server_set(s1) ? -C3_EINVAL : 0;
    case C3_SYS_POWEROFF:
        if (!may_power()) return -C3_EPERM;
        system_shutdown(false);             /* settings, the log and open files are written first */
    case C3_SYS_REBOOT:
        if (!may_power()) return -C3_EPERM;
        system_shutdown(true);
    case C3_SYS_END_REQUEST:
        if (!may_power()) return -C3_EPERM;
        system_shutdown_request(a[1] != 0);
        return 0;
    default:
        return -C3_EINVAL;
    }
}
SYSCALL(C3_sys_ctl, PERM_SYSTEM, sys_sys_ctl);

/* The zone table has a call of its own, open to every program: C3_sys_ctl is for system apps only. It reads a
 * constant of the image and writes nothing but the caller's own buffer, which copy_to_user() checks page by page. */
static long sys_tz_table_read(struct proc *p, const uint64_t *a)
{
    size_t len;
    const void *data = tz_builtin(&len);
    long max = (long)a[1];
    size_t n = max <= 0 ? 0 : (size_t)max < len ? (size_t)max : len;
    if (n && copy_to_user(p, a[0], data, n)) return -C3_EFAULT;
    return (long)len;
}
SYSCALL(C3_tz_table, PERM_NONE, sys_tz_table_read);
