/* Watches and their queues (include/fsnotify.h). One mutex, taken after the file system lock when both are held. */
#include "kernel.h"
#include "ksync.h"
#include "poll.h"
#include "vfs.h"
#include "fsnotify.h"

enum { E_NOMEM = 12, E_INVAL = 22, E_MFILE = 24, E_NOSPC = 28 };

struct event { int32_t wd; uint32_t mask, cookie, len; };       /* then len bytes of name, a multiple of 16 */

static struct instance { bool used; uint8_t *queue; uint32_t bytes; bool overflow; int next_wd; } instances[FSN_INSTANCES];
static struct watch { char *path; uint32_t mask; int wd; uint8_t instance; bool dir; } watches[FSN_WATCHES];
static struct rmutex mutex = RMUTEX_INIT;
volatile int fsn_watches;

static void enter(void) { task_nokill_enter(); rmutex_lock(&mutex); }
static void leave(void) { rmutex_unlock(&mutex); task_nokill_leave(); }

const void *fsn_key(int i) { return &instances[i]; }

/* Room for one more event of no name is always kept, so that an overflow can be said. Mutex held. */
static void queue(int i, int wd, uint32_t mask, uint32_t cookie, const char *name)
{
    struct instance *in = &instances[i];
    uint32_t len = name && *name ? (uint32_t)(strlen(name) + 16) & ~15u : 0;
    if (in->overflow) return;
    struct event e = { wd, mask, cookie, len };
    if (in->bytes + sizeof(e) + len > FSN_QUEUE - sizeof(e)) {
        e = (struct event){ -1, FSN_Q_OVERFLOW, 0, 0 };
        len = 0;
        in->overflow = true;
    }
    memcpy(in->queue + in->bytes, &e, sizeof(e));
    memset(in->queue + in->bytes + sizeof(e), 0, len);
    if (len) strlcpy((char *)in->queue + in->bytes + sizeof(e), name, len);
    in->bytes += (uint32_t)sizeof(e) + len;
    poll_notify(in);
}

/* A watch ends: says so, and is free. Mutex held. */
static void end(struct watch *w)
{
    queue(w->instance, w->wd, FSN_IGNORED, 0, NULL);
    kfree(w->path);
    w->path = NULL;
    fsn_watches--;
}

int fsn_open(void)
{
    int r = -E_MFILE;
    uint8_t *q = kmalloc_owner(FSN_QUEUE, OWNER_KERNEL);
    if (!q) return -E_NOMEM;
    enter();
    for (int i = 0; i < FSN_INSTANCES && r < 0; i++)
        if (!instances[i].used) { instances[i] = (struct instance){ true, q, 0, false, 0 }; r = i; }
    leave();
    if (r < 0) kfree(q);
    return r;
}

void fsn_close(int i)
{
    enter();
    for (int k = 0; k < FSN_WATCHES; k++)
        if (watches[k].path && watches[k].instance == i) { kfree(watches[k].path); watches[k].path = NULL; fsn_watches--; }
    kfree(instances[i].queue);
    instances[i] = (struct instance){ 0 };
    leave();
}

int fsn_add(int i, const char *path, uint32_t mask, bool dir)
{
    struct watch *free = NULL;
    int r = 0;
    enter();
    for (int k = 0; k < FSN_WATCHES && !r; k++) {
        struct watch *w = &watches[k];
        if (!w->path) { if (!free) free = w; }
        else if (w->instance == i && !strcmp(w->path, path)) { w->mask = mask; r = w->wd; }
    }
    if (!r) {
        size_t n = strlen(path) + 1;
        char *copy = free ? kmalloc_owner(n, OWNER_KERNEL) : NULL;
        if (!copy) r = free ? -E_NOMEM : -E_NOSPC;
        else {
            strlcpy(copy, path, n);
            *free = (struct watch){ copy, mask, ++instances[i].next_wd, (uint8_t)i, dir };
            fsn_watches++;
            r = free->wd;
        }
    }
    leave();
    return r;
}

int fsn_remove(int i, int wd)
{
    int r = -E_INVAL;
    enter();
    for (int k = 0; k < FSN_WATCHES && r; k++)
        if (watches[k].path && watches[k].instance == i && watches[k].wd == wd) { end(&watches[k]); r = 0; }
    leave();
    return r;
}

long fsn_read(int i, void *buf, size_t n)
{
    struct instance *in = &instances[i];
    size_t take = 0;
    long r;
    enter();
    while (take < in->bytes) {
        struct event e;
        memcpy(&e, in->queue + take, sizeof(e));
        if (take + sizeof(e) + e.len > n) break;
        take += sizeof(e) + e.len;
    }
    r = take ? (long)take : in->bytes ? -E_INVAL : 0;
    if (take) {
        memcpy(buf, in->queue, take);
        in->bytes -= (uint32_t)take;
        for (uint32_t k = 0; k < in->bytes; k++) in->queue[k] = in->queue[take + k];
        if (!in->bytes) in->overflow = false;
    }
    leave();
    return r;
}

size_t fsn_pending(int i) { return instances[i].bytes; }

/* The name of `path` in folder `dir`, or NULL if it is not directly in it */
static const char *name_in(const char *dir, const char *path)
{
    size_t n = strlen(dir);
    if (strncmp(path, dir, n)) return NULL;
    const char *rest = path + n;
    if (n > 1) { if (*rest != '/') return NULL; rest++; }       /* "/" ends in the slash already */
    for (const char *c = rest; *c; c++) if (*c == '/') return NULL;
    return *rest ? rest : NULL;
}

/* Mutex held */
static void report(const char *path, uint32_t mask, uint32_t cookie, bool dir)
{
    uint32_t isdir = dir ? FSN_ISDIR : 0;
    for (int k = 0; k < FSN_WATCHES; k++) {
        struct watch *w = &watches[k];
        if (!w->path || !(w->mask & mask)) continue;
        const char *name = w->dir ? name_in(w->path, path) : NULL;
        if (name) queue(w->instance, w->wd, mask | isdir, cookie, name);
        else if (!strcmp(w->path, path) && !(mask & (FSN_CREATE | FSN_DELETE | FSN_MOVED_FROM | FSN_MOVED_TO)))
            queue(w->instance, w->wd, mask | isdir, cookie, NULL);
    }
}

void fsn_event(const char *path, uint32_t mask, uint32_t cookie, bool dir)
{
    if (!fsn_watches) return;
    enter();
    report(path, mask, cookie, dir);
    leave();
}

void fsn_moved(const char *from, const char *to, bool dir)
{
    static uint32_t cookies;
    if (!fsn_watches) return;
    size_t n = strlen(from);
    enter();
    if (to) {
        uint32_t cookie = ++cookies;
        report(from, FSN_MOVED_FROM, cookie, dir);
        report(to, FSN_MOVED_TO, cookie, dir);
    } else report(from, FSN_DELETE, 0, dir);
    for (int k = 0; k < FSN_WATCHES; k++) {
        struct watch *w = &watches[k];
        if (!w->path) continue;
        if (to && !strcmp(w->path, to)) { end(w); continue; }          /* what was there was replaced */
        if (strncmp(w->path, from, n) || (w->path[n] && w->path[n] != '/')) continue;
        if (!to) {
            if (w->mask & FSN_DELETE_SELF) queue(w->instance, w->wd, FSN_DELETE_SELF, 0, NULL);
            end(w);
        } else {
            size_t len = strlen(to) + strlen(w->path + n) + 1;
            char *now = len <= VPATH_MAX ? kmalloc_owner(len, OWNER_KERNEL) : NULL;
            if (!now) { end(w); continue; }
            ksnprintf(now, len, "%s%s", to, w->path + n);
            if (!w->path[n] && (w->mask & FSN_MOVE_SELF)) queue(w->instance, w->wd, FSN_MOVE_SELF, 0, NULL);
            kfree(w->path);
            w->path = now;
        }
    }
    leave();
}
