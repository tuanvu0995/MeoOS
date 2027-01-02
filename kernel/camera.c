/* The camera core (include/camera.h, docs/apps/camera-design.md): the cameras present, who holds each one, the
 * frame buffers of a running stream, and everything that ends a stream. It knows sources, not devices.
 *
 * Locks, in this order:
 *   cam_lock    the table, open, close, start and stop. A source's start and stop are called with it held.
 *   the kernel lock (arch_irq_save)    what a source's callback and the listeners touch: buffer indexes,
 *               frame headers, `dead`, `gone`, `owner`. Held for a few instructions, never across a copy.
 * A context that may not sleep (an unplug, a permission withdrawn, the session locking) only marks the stream
 * dead under the kernel lock and wakes the "camera" task, which stops the device. */
#include "kernel.h"
#include "ksync.h"
#include "page.h"
#include "poll.h"
#include "privacy.h"
#include "sandbox.h"
#include "session.h"
#include "c3os_syscall.h"
#include "camera.h"

enum { LIVE, DEAD_GONE, DEAD_DENIED, DEAD_STOPPED };    /* why no more frames reach the owner */

struct camera_buffers {
    uint32_t refs, size;                        /* size: bytes of one buffer, whole pages */
    uint8_t *mem[CAM_BUFFERS];
};

struct camera_sink {
    struct camera_handle *owner;                /* the poll key */
    struct camera_buffers *bufs;                /* one reference; NULL while the stream is stopped */
    uint32_t bytes[CAM_BUFFERS], seq[CAM_BUFFERS];
    uint64_t ts[CAM_BUFFERS];
    uint8_t  fill, ready, held;                 /* a permutation of the buffer indexes */
    bool     fresh;                             /* `ready` holds a frame not taken yet */
    uint32_t count;                             /* frames completed */
};

struct camera {
    bool used, gone;
    uint32_t id;
    const struct camera_source *src;
    void *dev;
    char name[32];
    struct camera_handle *owner;
};

struct camera_handle {
    struct camera *cam;                         /* NULL once an unplugged camera left the table */
    char app[32];
    int  uid;
    bool system;
    bool running;                               /* the source was started and not stopped since */
    int  dead;                                  /* LIVE or DEAD_* */
    struct camera_sink sink;
};

static struct camera table[CAM_MAX];
static struct rmutex cam_lock = RMUTEX_INIT;
static uint32_t next_id;
static sem_t work;
static bool task_started;
static bool session_closed;                     /* locked or logging out: nothing starts */

/* ---- buffers ---- */

static void buffers_free(struct camera_buffers *b)
{
    for (int i = 0; i < CAM_BUFFERS; i++)
        if (b->mem[i]) page_free_n(b->mem[i], b->size / PAGE_SIZE);
    kfree(b);
}

static struct camera_buffers *buffers_new(uint32_t frame_max)
{
    struct camera_buffers *b = kmalloc_owner(sizeof(*b), OWNER_KERNEL);
    if (!b) return NULL;
    memset(b, 0, sizeof(*b));
    b->refs = 1;
    b->size = (uint32_t)PAGE_ALIGN(frame_max);
    for (int i = 0; i < CAM_BUFFERS; i++)
        if (!(b->mem[i] = page_alloc(b->size / PAGE_SIZE))) { buffers_free(b); return NULL; }
    return b;
}

void camera_buffers_get(struct camera_buffers *b)
{
    irq_state_t s = arch_irq_save();
    b->refs++;
    arch_irq_restore(s);
}

/* A program's mappings hold references of their own on the pages, so freeing here takes nothing from them */
void camera_buffers_put(struct camera_buffers *b)
{
    irq_state_t s = arch_irq_save();
    bool last = !--b->refs;
    arch_irq_restore(s);
    if (last) buffers_free(b);
}

uint32_t camera_buffers_size(const struct camera_buffers *b) { return b->size; }

void *camera_buffers_page(struct camera_buffers *b, uint64_t off)
{
    uint64_t i = off / b->size;
    return i < CAM_BUFFERS ? b->mem[i] + off % b->size : NULL;
}

/* ---- ending a stream ---- */

/* From any context that may call poll_notify(). The first reason stays, but an unplug overrides it. */
static void mark_dead(struct camera_handle *h, int why)
{
    irq_state_t s = arch_irq_save();
    if (h->dead == LIVE || why == DEAD_GONE) h->dead = why;
    arch_irq_restore(s);
    poll_notify(h);
}

/* cam_lock held */
static void device_stop(struct camera_handle *h)
{
    if (!h->running) return;
    h->cam->src->stop(h->cam->dev);             /* no frame arrives after this */
    irq_state_t s = arch_irq_save();
    h->running = false;
    struct camera_buffers *b = h->sink.bufs;
    h->sink.bufs = NULL;
    h->sink.fresh = false;
    arch_irq_restore(s);
    camera_buffers_put(b);
    privacy_end(PRIV_CAMERA, h->app, h->uid);
}

/* Runs under the display server's lock: it only marks and wakes */
static void on_session(const struct session_event *ev, void *arg)
{
    (void)arg;
    if (ev->type == SESSION_EV_UNLOCK || ev->type == SESSION_EV_LOGIN) session_closed = false;
    if (ev->type != SESSION_EV_LOCK && ev->type != SESSION_EV_LOGOUT) return;
    session_closed = true;
    irq_state_t s = arch_irq_save();
    for (int i = 0; i < CAM_MAX; i++)
        if (table[i].used && table[i].owner) mark_dead(table[i].owner, DEAD_STOPPED);
    arch_irq_restore(s);
    sem_post(&work);
}

static void on_grant(const char *app_id, int uid, int perm, bool allowed)
{
    (void)allowed;                              /* two changes may arrive in either order: ask again */
    if (perm != SBX_CAMERA || sbx_query(app_id, uid, SBX_CAMERA) == SBX_ALLOW) return;
    irq_state_t s = arch_irq_save();
    for (int i = 0; i < CAM_MAX; i++) {
        struct camera_handle *h = table[i].used ? table[i].owner : NULL;
        if (h && !h->system && h->uid == uid && !strcmp(h->app, app_id)) mark_dead(h, DEAD_DENIED);
    }
    arch_irq_restore(s);
    sem_post(&work);
}

/* The listeners are added by the task itself: a session listener lasts as long as the task that added it */
static void camera_task(void *arg)
{
    (void)arg;
    if (session_subscribe(on_session, NULL)) kprintf("[camera] no session events: streams go on when locked\n");
    if (sbx_on_change(on_grant)) kprintf("[camera] no permission events: a withdrawn grant waits for a restart\n");
    for (;;) {
        sem_wait(&work);
        rmutex_lock(&cam_lock);
        for (int i = 0; i < CAM_MAX; i++) {
            struct camera *c = &table[i];
            if (!c->used) continue;
            struct camera_handle *h = c->owner;
            if (h && h->dead != LIVE) device_stop(h);
            if (!c->gone) continue;
            if (c->src->release) c->src->release(c->dev);
            irq_state_t s = arch_irq_save();
            if (h) h->cam = NULL;
            c->owner = NULL;
            c->used = false;
            arch_irq_restore(s);
        }
        rmutex_unlock(&cam_lock);
    }
}

/* cam_lock held. The task and the listeners exist from the first camera on: a system without one pays nothing. */
static bool task_start(void)
{
    if (task_started) return true;
    sem_init(&work, 0);
    if (task_create("camera", camera_task, NULL, 8192, 3, NULL) < 0) return false;
    return task_started = true;
}

/* ---- sources ---- */

int camera_register(const char *name, const struct camera_source *src, void *dev)
{
    int id = -1;
    rmutex_lock(&cam_lock);
    for (int i = 0; task_start() && i < CAM_MAX; i++) {
        struct camera *c = &table[i];
        if (c->used) continue;
        memset(c, 0, sizeof(*c));
        strlcpy(c->name, name, sizeof(c->name));
        c->src = src;
        c->dev = dev;
        c->id = next_id++;
        c->used = true;
        id = (int)c->id;
        break;
    }
    rmutex_unlock(&cam_lock);
    return id;
}

void camera_unregister(int id)
{
    irq_state_t s = arch_irq_save();
    for (int i = 0; i < CAM_MAX; i++) {
        struct camera *c = &table[i];
        if (!c->used || c->gone || c->id != (uint32_t)id) continue;
        c->gone = true;
        if (c->owner) mark_dead(c->owner, DEAD_GONE);
        sem_post(&work);
    }
    arch_irq_restore(s);
}

uint8_t *camera_fill_buffer(struct camera_sink *s, uint32_t *size)
{
    *size = s->bufs->size;
    return s->bufs->mem[s->fill];
}

void camera_frame_done(struct camera_sink *s, uint32_t bytes, uint64_t timestamp_us)
{
    irq_state_t f = arch_irq_save();
    bool deliver = bytes && s->owner->dead == LIVE && s->bufs && bytes <= s->bufs->size;
    if (deliver) {
        uint8_t i = s->fill;
        s->bytes[i] = bytes;
        s->seq[i] = ++s->count;
        s->ts[i] = timestamp_us;
        s->fill = s->ready;
        s->ready = i;
        s->fresh = true;
    }
    arch_irq_restore(f);
    if (deliver) poll_notify(s->owner);
}

/* ---- programs ---- */

int camera_list(struct cam_info *out, int max, bool with_user)
{
    int n = 0;
    rmutex_lock(&cam_lock);
    for (int i = 0; i < CAM_MAX && n < max; i++) {
        const struct camera *c = &table[i];
        if (!c->used || c->gone) continue;
        memset(&out[n], 0, sizeof(out[n]));
        out[n].id = c->id;
        memcpy(out[n].name, c->name, sizeof(out[n].name));
        if (c->owner) {
            out[n].flags = CAM_F_BUSY;
            if (with_user) strlcpy(out[n].user, c->owner->app, sizeof(out[n].user));
        }
        n++;
    }
    rmutex_unlock(&cam_lock);
    return n;
}

int camera_open(uint32_t id, const char *app, int uid, bool system, struct camera_handle **out)
{
    if (session_closed || session_state() != SESSION_ACTIVE) return -C3_EPERM;
    int r = -C3_ENODEV;
    rmutex_lock(&cam_lock);
    for (int i = 0; i < CAM_MAX; i++) {
        struct camera *c = &table[i];
        if (!c->used || c->gone || c->id != id) continue;
        struct camera_handle *h = c->owner ? NULL : kmalloc_owner(sizeof(*h), OWNER_KERNEL);
        if (!h) { r = c->owner ? -C3_EBUSY : -C3_ENOMEM; break; }
        memset(h, 0, sizeof(*h));
        h->cam = c;
        h->uid = uid;
        h->system = system;
        h->sink.owner = h;
        strlcpy(h->app, app, sizeof(h->app));
        irq_state_t s = arch_irq_save();
        c->owner = h;
        arch_irq_restore(s);
        *out = h;
        r = 0;
        break;
    }
    rmutex_unlock(&cam_lock);
    return r;
}

void camera_close(struct camera_handle *h)
{
    rmutex_lock(&cam_lock);
    if (h->cam) {
        device_stop(h);
        irq_state_t s = arch_irq_save();
        h->cam->owner = NULL;
        arch_irq_restore(s);
    }
    rmutex_unlock(&cam_lock);
    kfree(h);
}

/* cam_lock held. The modes that fit the limits; index[i] is the source's number of out[i]. */
static int modes_of(const struct camera *c, struct cam_mode *out, uint8_t *index)
{
    int n = c->src->modes(c->dev, out, CAM_MODES_MAX), kept = 0;
    for (int i = 0; i < n && i < CAM_MODES_MAX; i++) {
        if (!out[i].frame_max || out[i].frame_max > CAM_FRAME_MAX) continue;
        index[kept] = (uint8_t)i;
        out[kept++] = out[i];
    }
    return kept;
}

int camera_modes(struct camera_handle *h, struct cam_mode *out, int max)
{
    struct cam_mode all[CAM_MODES_MAX];
    uint8_t index[CAM_MODES_MAX];
    int n = -C3_ENODEV;
    rmutex_lock(&cam_lock);
    if (h->cam && !h->cam->gone) {
        n = modes_of(h->cam, all, index);
        if (n > max) n = max;
        memcpy(out, all, (size_t)n * sizeof(*out));
    }
    rmutex_unlock(&cam_lock);
    return n;
}

/* cam_lock held */
static int stream_start(struct camera_handle *h, uint32_t mode, struct camera_buffers **bufs)
{
    struct cam_mode all[CAM_MODES_MAX];
    uint8_t index[CAM_MODES_MAX];
    if (!h->cam || h->cam->gone) return -C3_ENODEV;
    if (h->running && h->dead == LIVE) return -C3_EBUSY;
    device_stop(h);                                 /* one the task has not come to yet */
    if (mode >= (uint32_t)modes_of(h->cam, all, index)) return -C3_EINVAL;

    /* Cleared before the checks: what is withdrawn after them marks the stream again */
    irq_state_t s = arch_irq_save();
    if (h->dead != DEAD_GONE) h->dead = LIVE;
    arch_irq_restore(s);
    if (session_closed || session_state() != SESSION_ACTIVE) return -C3_EPIPE;
    if (!h->system && sbx_query(h->app, h->uid, SBX_CAMERA) != SBX_ALLOW) return -C3_EACCES;

    struct camera_buffers *b = buffers_new(all[mode].frame_max);
    if (!b) return -C3_ENOMEM;
    s = arch_irq_save();
    h->sink = (struct camera_sink){ .owner = h, .bufs = b, .fill = 0, .ready = 1, .held = 2 };
    h->running = true;
    arch_irq_restore(s);
    privacy_begin(PRIV_CAMERA, h->app, h->uid);    /* before the device runs, so that it never runs unseen */
    int r = h->cam->src->start(h->cam->dev, index[mode], &h->sink);
    if (r) {
        s = arch_irq_save();
        h->running = false;
        h->sink.bufs = NULL;
        arch_irq_restore(s);
        privacy_end(PRIV_CAMERA, h->app, h->uid);
        camera_buffers_put(b);
        return r;
    }
    camera_buffers_get(b);
    *bufs = b;
    return 0;
}

int camera_start(struct camera_handle *h, uint32_t mode, struct camera_buffers **bufs)
{
    rmutex_lock(&cam_lock);
    int r = stream_start(h, mode, bufs);
    rmutex_unlock(&cam_lock);
    return r;
}

void camera_stop(struct camera_handle *h)
{
    rmutex_lock(&cam_lock);
    device_stop(h);
    rmutex_unlock(&cam_lock);
}

static long dead_error(int why)
{
    return why == DEAD_GONE ? -C3_ENODEV : why == DEAD_DENIED ? -C3_EACCES : -C3_EPIPE;
}

int camera_take(struct camera_handle *h, struct cam_frame *f)
{
    int r = 0;
    irq_state_t s = arch_irq_save();
    struct camera_sink *k = &h->sink;
    if (h->dead != LIVE) r = (int)dead_error(h->dead);
    else if (!h->running) r = -C3_EINVAL;
    else if (!k->fresh) r = -C3_EAGAIN;
    else {
        uint8_t i = k->ready;
        k->ready = k->held;
        k->held = i;
        k->fresh = false;
        f->index = i;
        f->size = k->bytes[i];
        f->seq = k->seq[i];
        f->flags = f->reserved = 0;
        f->timestamp_us = k->ts[i];
    }
    arch_irq_restore(s);
    return r;
}

unsigned camera_poll(struct camera_handle *h)
{
    irq_state_t s = arch_irq_save();
    unsigned r = h->dead == DEAD_GONE ? POLLHUP : h->dead != LIVE ? POLLERR : h->running && h->sink.fresh ? POLLIN : 0;
    arch_irq_restore(s);
    return r;
}
