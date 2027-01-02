/* Synchronisation of the GPU core (docs/graphics/gpu-device.md, "Syncobjs and sync files"): sync files and DRM syncobjs,
 * binary and timeline, on top of the core's fences. A driver only signals fences.
 *
 * A syncobj is a list of points in rising order, each with a fence that has not signalled yet. What has
 * signalled is taken out as soon as anybody looks, so that no chain grows: a point that signalled behind one
 * that has not is folded into that one. A binary syncobj is the same with every point 0.
 *
 * A sync file is a set of fences and is signalled when all of them are. Merging two makes a new set, never a
 * set of sets.
 *
 * Every waiter watches one key, notified whenever a fence signals or a syncobj changes: a wake-up too many costs
 * a look, and none can be missed. No lock is held while anything sleeps. */
#include "gpu_core.h"
#include "gpu_abi.h"
#include "fdops.h"
#include "poll.h"
#include "signal.h"
#include "c3os_syscall.h"

#define SYNC_POINTS_MAX     64          /* points not yet signalled that one syncobj holds */
#define SYNC_FILE_FENCES    64
#define FENCE_DEPS_MAX      256         /* fences one submission waits for */
#define FENCE_SIGNALS_MAX   256         /* syncobjs one submission signals */
#define WAIT_SLICE_MS       100u        /* a kill is looked for this often */
#define DEPS_TIMEOUT_US     10000000u   /* work waited for before a submission that takes longer is hung */

struct point {
    struct point *next;
    uint64_t value;
    struct gpu_fence *fence;            /* NULL: signalled */
};

struct gpu_syncobj {
    uint32_t refs;                      /* handles, descriptors and callers at work on it */
    bool present;                       /* it has or had a fence since it was made or reset */
    uint64_t done;                      /* the highest point that has signalled */
    struct point *first, *last;
    uint32_t n;
};

struct gpu_signal {
    struct gpu_signal *next;
    struct gpu_syncobj *sync;
    struct point *point;                /* made ahead, so that nothing can fail once the device has the work */
};

struct sync_file {
    uint32_t refs;
    uint32_t n;
    bool mergeable;                     /* of a file with syncobjs: SYNC_IOC_MERGE answers */
    struct gpu_fence *fence[];
};

static const char sync_key;             /* what every waiter watches */

__attribute__((weak)) void win_gpu_signalled(void) { }       /* gui/compositor.c: a window may wait for it */

void gpu_sync_signalled(void)
{
    poll_notify(&sync_key);
    win_gpu_signalled();
    gpu_queue_wake();
}

/* ---- sleeping ---- */

/* Sleep until ready() says so. 0, -ETIME at 'end' (microseconds of the monotonic clock, 0: at once) or -EINTR. */
static long sleep_until(bool (*ready)(void *arg), void *arg, uint64_t end)
{
    if (ready(arg)) return 0;               /* as most are by then: no need to become a waiter */
    long r = 0;
    poll_begin();
    for (;;) {
        poll_watch(&sync_key);
        if (ready(arg)) break;
        if (gpu_driver_is_lost()) { r = -C3_EIO; break; }   /* what it waits for may never be submitted */
        uint64_t now = platform_time_us();
        if (now >= end) { r = -C3_ETIME; break; }
        if (task_kill_pending() || signal_pending()) { r = -C3_EINTR; break; }
        uint64_t left = (end - now) / 1000 + 1;
        poll_sleep(left < WAIT_SLICE_MS ? (uint32_t)left : WAIT_SLICE_MS);
    }
    poll_end();
    return r;
}

/* ---- syncobjs: the points (all with the core's lock held) ---- */

static void point_free(struct point *n)
{
    if (n->fence) gpu_fence_unref(n->fence);
    kfree(n);
}

/* Take out what has signalled */
static void advance(struct gpu_syncobj *s)
{
    struct point *prev = NULL, **link = &s->first;
    while (*link) {
        struct point *n = *link;
        if (n->fence && !n->fence->signalled) {
            prev = n;
            link = &n->next;
            continue;
        }
        if (prev) prev->value = n->value;                       /* reached when what is before it has been */
        else if (!n->next || n->next->value != n->value) s->done = n->value;
        *link = n->next;
        point_free(n);
        s->n--;
    }
    s->last = prev;
}

static void reset(struct gpu_syncobj *s)
{
    while (s->first) {
        struct point *n = s->first;
        s->first = n->next;
        point_free(n);
    }
    s->last = NULL;
    s->n = 0;
    s->done = 0;
    s->present = false;
}

/* Add 'n' (its fence referenced already) at its value. Value 0 replaces what there is: a binary signal. A value
 * below the last one counts as the last one: points only rise. */
static void append(struct gpu_syncobj *s, struct point *const *nodes, int count)
{
    advance(s);
    /* all of them go in before anything is taken out again: the first may signal while the rest are added, and
     * a point must not count as reached until every fence of it has */
    for (int i = 0; i < count; i++) {
        struct point *n = nodes[i];
        uint64_t top = s->last ? s->last->value : s->done;
        if (n->value && n->value < top) n->value = top;
        n->next = NULL;
        if (s->last) s->last->next = n;
        else s->first = n;
        s->last = n;
        s->n++;
    }
    s->present = true;
    advance(s);
}

static uint64_t top_point(struct gpu_syncobj *s) { return s->last ? s->last->value : s->done; }

/* Is there a fence for 'value' (0: any)? */
static bool available(struct gpu_syncobj *s, uint64_t value)
{
    return value ? top_point(s) >= value : s->present;
}

static bool signalled(struct gpu_syncobj *s, uint64_t value)
{
    advance(s);
    return value ? s->done >= value : s->present && !s->first;
}

/* The fences that have to signal for 'value' (0: all there are), each with a reference. -ENOENT: there is none
 * yet for that point. -ENOMEM: more than 'room'. */
static int fences_of(struct gpu_syncobj *s, uint64_t value, struct gpu_fence **out, int room)
{
    advance(s);
    if (!available(s, value)) return -C3_ENOENT;
    if (value && s->done >= value) return 0;
    int n = 0;
    for (struct point *x = s->first, *prev = NULL; x; prev = x, x = x->next) {
        if (value && prev && prev->value >= value && x->value != prev->value) break;
        if (n == room) {
            while (n) gpu_fence_unref(out[--n]);
            return -C3_ENOMEM;
        }
        gpu_fence_ref(out[n] = x->fence);
        n++;
    }
    return n;
}

/* ---- syncobjs: objects, descriptors and handles ---- */

static void syncobj_ref(struct gpu_syncobj *s)
{
    irq_state_t m = arch_irq_save();
    s->refs++;
    arch_irq_restore(m);
}

static void syncobj_unref(struct gpu_syncobj *s)
{
    irq_state_t m = arch_irq_save();
    bool last = !--s->refs;
    arch_irq_restore(m);
    if (!last) return;                  /* nobody else can reach it now: no lock needed */
    reset(s);
    kfree(s);
}

static struct gpu_syncobj *syncobj_new(void)
{
    struct gpu_syncobj *s = kmalloc_owner(sizeof(*s), OWNER_KERNEL);
    if (s) *s = (struct gpu_syncobj){ .refs = 1 };
    return s;
}

static void syncobj_fd_close(void *obj) { syncobj_unref(obj); }
static bool syncobj_fd_ref(void *obj) { syncobj_ref(obj); return true; }
static const struct fdops syncobj_ops = { .close = syncobj_fd_close, .ref = syncobj_fd_ref };

/* Give 's' and the caller's reference to the file. The handle, or -errno with the reference dropped. */
static int handle_add(struct gpu_file *f, struct gpu_syncobj *s)
{
    int r = -C3_ENOMEM;
    gpu_lock();
    if (!f->sync && (f->sync = kmalloc_owner(GPU_SYNCOBJS * sizeof(*f->sync), OWNER_KERNEL)))
        memset(f->sync, 0, GPU_SYNCOBJS * sizeof(*f->sync));
    for (uint32_t i = f->sync_free; f->sync && i < GPU_SYNCOBJS; i++)
        if (!f->sync[i]) {
            f->sync[i] = s;
            f->sync_free = i + 1;
            r = (int)i + 1;
            break;
        }
    gpu_unlock();
    if (r < 0) syncobj_unref(s);
    return r;
}

/* The syncobj of a handle with a reference for the caller, or NULL (with the core's lock held) */
static struct gpu_syncobj *handle_look(struct gpu_file *f, uint32_t handle)
{
    struct gpu_syncobj *s = f->sync && handle && handle <= GPU_SYNCOBJS ? f->sync[handle - 1] : NULL;
    if (s) syncobj_ref(s);
    return s;
}

static struct gpu_syncobj *handle_get(struct gpu_file *f, uint32_t handle)
{
    gpu_lock();
    struct gpu_syncobj *s = handle_look(f, handle);
    gpu_unlock();
    return s;
}

static long handle_destroy(struct gpu_file *f, uint32_t handle)
{
    struct gpu_syncobj *s = NULL;
    gpu_lock();
    if (f->sync && handle && handle <= GPU_SYNCOBJS) {
        s = f->sync[handle - 1];
        f->sync[handle - 1] = NULL;
        if (handle - 1 < f->sync_free) f->sync_free = handle - 1;
    }
    gpu_unlock();
    if (!s) return -C3_EINVAL;
    syncobj_unref(s);
    return 0;
}

void gpu_sync_close_file(struct gpu_file *f)
{
    if (!f->sync) return;
    for (uint32_t i = 1; i <= GPU_SYNCOBJS; i++) handle_destroy(f, i);
    kfree(f->sync);
    f->sync = NULL;
}

/* The syncobjs of a program's array of handles, with references, and a number for each: the points of a timeline
 * call. Nearly every call names a few, and a frame makes several of them: those need no memory of their own. */
#define SET_FEW     8
struct set {
    uint32_t n;
    struct gpu_syncobj **obj;
    uint64_t *points;
    struct gpu_syncobj *few_obj[SET_FEW];
    uint64_t few_points[SET_FEW];
};

static void set_put(struct set *set)
{
    while (set->n) syncobj_unref(set->obj[--set->n]);
    if (set->obj != set->few_obj) kfree(set->obj);
    if (set->points != set->few_points) kfree(set->points);
}

/* 'upoints' 0: every point is 0. On failure nothing is left to put back. */
static long set_get(struct gpu_file *f, struct proc *p, uint64_t uhandles, uint64_t upoints, uint32_t count,
                    struct set *set)
{
    if (!count || count > GPU_SYNCOBJS) return -C3_EINVAL;
    uint32_t few[SET_FEW], *handles = few;
    set->n = 0;
    set->obj = set->few_obj;
    set->points = set->few_points;
    if (count > SET_FEW) {
        handles = kmalloc_owner(count * sizeof(*handles), OWNER_KERNEL);
        set->obj = kmalloc_owner(count * sizeof(*set->obj), OWNER_KERNEL);
        set->points = kmalloc_owner(count * sizeof(*set->points), OWNER_KERNEL);
    }
    long r = !handles || !set->obj || !set->points ? -C3_ENOMEM
             : copy_from_user(p, handles, uhandles, count * sizeof(*handles)) ? -C3_EFAULT : 0;
    if (!r && !upoints) memset(set->points, 0, count * sizeof(*set->points));
    else if (!r && copy_from_user(p, set->points, upoints, count * sizeof(*set->points))) r = -C3_EFAULT;
    if (!r) {
        gpu_lock();
        while (set->n < count && (set->obj[set->n] = handle_look(f, handles[set->n]))) set->n++;
        gpu_unlock();
        if (set->n < count) r = -C3_ENOENT;
    }
    if (handles != few) kfree(handles);
    if (r) set_put(set);
    return r;
}

/* A signalled point, or one with 'fence' */
static struct point *point_new(uint64_t value, struct gpu_fence *fence)
{
    struct point *n = kmalloc_owner(sizeof(*n), OWNER_KERNEL);
    if (!n) return NULL;
    *n = (struct point){ .value = value, .fence = fence };
    if (fence) gpu_fence_ref(fence);
    return n;
}

/* Put 'count' fences (0: a signalled point) at 'value'; value 0 replaces what the syncobj had */
static long attach(struct gpu_syncobj *s, uint64_t value, struct gpu_fence *const *fences, int count)
{
    struct point *nodes[SYNC_FILE_FENCES];
    int n = count ? count : 1;
    if (n > SYNC_FILE_FENCES) return -C3_ENOMEM;
    for (int i = 0; i < n; i++)
        if (!(nodes[i] = point_new(value, count ? fences[i] : NULL))) {
            while (i) point_free(nodes[--i]);
            return -C3_ENOMEM;
        }
    long r = 0;
    gpu_lock();
    advance(s);
    if (value && s->n + (uint32_t)n > SYNC_POINTS_MAX) {
        r = -C3_ENOMEM;
    } else {
        if (!value) reset(s);
        append(s, nodes, n);
    }
    gpu_unlock();
    if (r)
        for (int i = 0; i < n; i++) point_free(nodes[i]);
    else gpu_sync_signalled();
    return r;
}

/* ---- sync files ---- */

static void sync_file_ref(struct sync_file *x)
{
    irq_state_t m = arch_irq_save();
    x->refs++;
    arch_irq_restore(m);
}

static void sync_file_unref(void *obj)
{
    struct sync_file *x = obj;
    irq_state_t m = arch_irq_save();
    bool last = !--x->refs;
    arch_irq_restore(m);
    if (!last) return;
    for (uint32_t i = 0; i < x->n; i++) gpu_fence_unref(x->fence[i]);
    kfree(x);
}

static bool sync_file_fd_ref(void *obj) { sync_file_ref(obj); return true; }

static unsigned sync_file_poll(void *obj)
{
    struct sync_file *x = obj;
    poll_watch(&sync_key);
    for (uint32_t i = 0; i < x->n; i++)
        if (!x->fence[i]->signalled) return 0;
    return POLLIN;
}

static long sync_file_ioctl(void *obj, unsigned long req, uint64_t arg, struct proc *p);
static const struct fdops sync_file_ops = { .close = sync_file_unref, .ref = sync_file_fd_ref, .poll = sync_file_poll,
                                            .ioctl = sync_file_ioctl };

bool gpu_sync_is(const struct fdops *ops) { return ops == &sync_file_ops || ops == &syncobj_ops; }

/* A descriptor of a new sync file of these fences, or -errno */
static int sync_file_fd(struct proc *p, struct gpu_fence *const *fences, uint32_t n, uint32_t flags, bool mergeable)
{
    struct sync_file *x = kmalloc_owner(sizeof(*x) + n * sizeof(x->fence[0]), OWNER_KERNEL);
    if (!x) return -C3_ENOMEM;
    x->refs = 1;
    x->n = n;
    x->mergeable = mergeable;
    for (uint32_t i = 0; i < n; i++) gpu_fence_ref(x->fence[i] = fences[i]);
    int fd = proc_fd_install(p, &sync_file_ops, x);
    if (fd < 0) sync_file_unref(x);
    else proc_slot(p, fd)->flags |= flags;
    return fd;
}

int gpu_sync_file_new(struct proc *p, struct gpu_fence *const *fences, uint32_t n)
{
    return sync_file_fd(p, fences, n, PFD_CLOEXEC, true);
}

int gpu_sync_file_fences(struct proc *p, int fd, struct gpu_fence **out, uint32_t room)
{
    struct sync_file *x = gpu_fd_object(p, fd, &sync_file_ops);
    if (!x) return -C3_EINVAL;
    int n = x->n <= room ? (int)x->n : -C3_ENOMEM;
    for (int i = 0; i < n; i++) gpu_fence_ref(out[i] = x->fence[i]);
    sync_file_unref(x);
    return n;
}

int gpu_fence_fd(struct gpu_fence *fence, struct proc *p)
{
    fence->sealed = true;
    return sync_file_fd(p, &fence, 1, 0, fence->file->features & GPU_FEATURE_SYNCOBJ);
}

/* SYNC_IOC_MERGE: the fences of two sync files that have not signalled, each once */
static long merge(struct sync_file *a, struct sync_file *b, struct proc *p)
{
    struct gpu_fence *all[SYNC_FILE_FENCES];
    uint32_t n = 0;
    const struct sync_file *both[2] = { a, b };
    for (int k = 0; k < 2; k++)
        for (uint32_t i = 0; i < both[k]->n; i++) {
            struct gpu_fence *x = both[k]->fence[i];
            uint32_t j = 0;
            while (j < n && all[j] != x) j++;
            if (x->signalled || j < n) continue;
            if (n == SYNC_FILE_FENCES) return -C3_ENOMEM;
            all[n++] = x;
        }
    return sync_file_fd(p, all, n, PFD_CLOEXEC, true);
}

/* For the display server (include/gpu.h): struct gpu_sync is a sync file */
struct gpu_sync *gpu_sync_get(struct proc *p, int fd) { return gpu_fd_object(p, fd, &sync_file_ops); }
void gpu_sync_put(struct gpu_sync *s) { sync_file_unref(s); }

int gpu_sync_done(const struct gpu_sync *s)
{
    const struct sync_file *x = (const struct sync_file *)s;
    bool ok = true;
    for (uint32_t i = 0; i < x->n; i++) {
        if (!x->fence[i]->signalled) return 0;
        ok = ok && x->fence[i]->ok;
    }
    return ok ? 1 : -1;
}

static long sync_file_ioctl(void *obj, unsigned long req, uint64_t arg, struct proc *p)
{
    struct sync_merge_data d;
    if (!((struct sync_file *)obj)->mergeable || (uint32_t)req != SYNC_IOC_MERGE) return -C3_ENOTTY;
    if (copy_from_user(p, &d, arg, sizeof(d))) return -C3_EFAULT;
    if (d.flags || d.pad) return -C3_EINVAL;
    task_nokill_enter();
    sync_file_ref(obj);
    struct sync_file *other = gpu_fd_object(p, d.fd2, &sync_file_ops);
    long r = other ? merge(obj, other, p) : -C3_EINVAL;
    if (other) sync_file_unref(other);
    sync_file_unref(obj);
    if (r >= 0) {
        d.fence = (int32_t)r;
        r = 0;
        if (copy_to_user(p, arg, &d, sizeof(d))) {
            proc_fd_close(p, d.fence);
            r = -C3_EFAULT;
        }
    }
    task_nokill_leave();
    return r;
}

/* ---- what a driver's submission waits for and signals (include/gpu.h) ---- */

static bool deps_room(struct gpu_fence *x)
{
    if (!x->deps) x->deps = kmalloc_owner(FENCE_DEPS_MAX * sizeof(*x->deps), OWNER_KERNEL);
    return x->deps;
}

int gpu_fence_depend(struct gpu_fence *x, struct gpu_fence *dep)
{
    for (uint32_t i = 0; i < x->ndeps; i++)
        if (x->deps[i] == dep) return 0;
    if (x->ndeps == FENCE_DEPS_MAX || !deps_room(x)) return -C3_ENOMEM;
    gpu_fence_ref(x->deps[x->ndeps++] = dep);
    return 0;
}

int gpu_fence_waits_for(struct gpu_fence *fence, uint32_t handle, uint64_t point)
{
    if (fence->sealed) return -C3_EINVAL;
    if (!deps_room(fence)) return -C3_ENOMEM;
    struct gpu_syncobj *s = handle_get(fence->file, handle);
    if (!s) return -C3_ENOENT;
    gpu_lock();
    int n = fences_of(s, point, fence->deps + fence->ndeps, (int)(FENCE_DEPS_MAX - fence->ndeps));
    gpu_unlock();
    syncobj_unref(s);
    if (n == -C3_ENOENT) return -C3_EINVAL;             /* nothing has been submitted for that point */
    if (n < 0) return n;
    fence->ndeps += (uint32_t)n;
    return 0;
}

static bool deps_done(void *arg)
{
    const struct gpu_fence *fence = arg;
    for (uint32_t i = 0; i < fence->ndeps; i++)
        if (!fence->deps[i]->signalled) return false;
    return true;
}

bool gpu_fence_deps_done(const struct gpu_fence *x) { return deps_done((void *)x); }

static bool all_signalled(void *arg)
{
    struct gpu_fence *const *x = arg;
    while (*x && (*x)->signalled) x++;
    return !*x;
}

long gpu_sync_wait_all(struct gpu_fence **fences) { return sleep_until(all_signalled, fences, UINT64_MAX); }

long gpu_fence_wait_deps(struct gpu_fence *fence)
{
    return sleep_until(deps_done, fence, platform_time_us() + DEPS_TIMEOUT_US);
}

int gpu_fence_signals(struct gpu_fence *fence, uint32_t handle, uint64_t point)
{
    uint32_t listed = 0;
    for (const struct gpu_signal *o = fence->signals; o; o = o->next) listed++;
    if (listed >= FENCE_SIGNALS_MAX) return -C3_ENOMEM;
    struct gpu_syncobj *s = handle_get(fence->file, handle);
    if (!s) return -C3_ENOENT;
    struct gpu_signal *out = kmalloc_owner(sizeof(*out), OWNER_KERNEL);
    struct point *n = out ? point_new(point, fence) : NULL;
    gpu_lock();
    advance(s);
    bool full = point && s->n >= SYNC_POINTS_MAX;
    gpu_unlock();
    if (!n || full) {
        if (n) point_free(n);
        kfree(out);
        syncobj_unref(s);
        return -C3_ENOMEM;
    }
    if (!fence->signals) gpu_fence_ref(fence);          /* for gpu_fence_publish(), however fast the device is */
    *out = (struct gpu_signal){ .next = fence->signals, .sync = s, .point = n };
    fence->signals = out;
    return 0;
}

static void signals_end(struct gpu_fence *fence, bool submitted)
{
    struct gpu_signal *out = fence->signals;
    fence->signals = NULL;
    while (out) {
        struct gpu_signal *next = out->next;
        if (submitted) {
            gpu_lock();
            if (!out->point->value) reset(out->sync);       /* a binary signal replaces what there was */
            append(out->sync, &out->point, 1);
            gpu_unlock();
        } else {
            point_free(out->point);
        }
        syncobj_unref(out->sync);
        kfree(out);
        out = next;
    }
}

void gpu_fence_publish(struct gpu_fence *fence, bool submitted)
{
    if (!fence->signals) return;
    signals_end(fence, submitted);
    gpu_sync_signalled();
    gpu_fence_unref(fence);
}

void gpu_sync_retire_fence(struct gpu_fence *x)
{
    for (uint32_t i = 0; i < x->ndeps; i++) gpu_fence_unref(x->deps[i]);
    kfree(x->deps);
    x->deps = NULL;
    x->ndeps = 0;
}

/* ---- ioctls ---- */

struct wait {
    struct gpu_syncobj *const *obj;
    const uint64_t *points;
    uint32_t n, flags, first;
};

static bool wait_done(void *arg)
{
    struct wait *w = arg;
    uint32_t good = 0, first = UINT32_MAX;
    gpu_lock();
    for (uint32_t i = 0; i < w->n; i++) {
        struct gpu_syncobj *s = w->obj[i];
        bool is = (w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) ? (advance(s), available(s, w->points[i]))
                                                                      : signalled(s, w->points[i]);
        if (!is) continue;
        good++;
        if (first == UINT32_MAX) first = i;
    }
    gpu_unlock();
    w->first = first;
    return (w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) ? good == w->n : good > 0;
}

static long wait_ioctl(struct gpu_file *f, struct proc *p, uint64_t uhandles, uint64_t upoints, uint32_t count,
                 int64_t timeout_nsec, uint32_t flags, uint32_t *first)
{
    if (flags & ~(uint32_t)(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                            DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE))
        return -C3_EINVAL;
    struct set set;
    long r = set_get(f, p, uhandles, upoints, count, &set);
    if (r) return r;
    struct wait w = { .obj = set.obj, .points = set.points, .n = set.n, .flags = flags };
    if (!(flags & (DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE))) {
        gpu_lock();
        for (uint32_t i = 0; i < count; i++)
            if (!available(set.obj[i], set.points[i])) r = -C3_EINVAL;
        gpu_unlock();
    }
    /* the timeout is a time of the monotonic clock, not a length */
    if (!r) r = sleep_until(wait_done, &w, timeout_nsec > 0 ? (uint64_t)timeout_nsec / 1000 : 0);
    if (!r) *first = w.first;
    set_put(&set);
    return r;
}

/* RESET, SIGNAL, TIMELINE_SIGNAL and QUERY: one step on every syncobj of a set */
static long on_each(struct gpu_file *f, struct proc *p, unsigned nr, uint64_t uhandles, uint64_t upoints,
                    uint32_t count, uint32_t flags)
{
    struct set set;
    bool query = nr == DRM_NR_SYNCOBJ_QUERY;
    long r = set_get(f, p, uhandles, query ? 0 : upoints, count, &set);
    if (r) return r;
    if (query) {
        gpu_lock();
        for (uint32_t i = 0; i < count; i++) {
            advance(set.obj[i]);
            set.points[i] = (flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) ? top_point(set.obj[i])
                                                                             : set.obj[i]->done;
        }
        gpu_unlock();
        if (copy_to_user(p, upoints, set.points, count * sizeof(*set.points))) r = -C3_EFAULT;
    } else if (nr == DRM_NR_SYNCOBJ_RESET) {
        gpu_lock();
        for (uint32_t i = 0; i < count; i++) reset(set.obj[i]);
        gpu_unlock();
        gpu_sync_signalled();
    } else {
        for (uint32_t i = 0; !r && i < count; i++) r = attach(set.obj[i], set.points[i], NULL, 0);
    }
    set_put(&set);
    return r;
}

static long transfer(struct gpu_file *f, struct proc *p, const struct drm_syncobj_transfer *a)
{
    if (a->flags & ~(uint32_t)DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) return -C3_EINVAL;
    struct gpu_syncobj *src = handle_get(f, a->src_handle), *dst = handle_get(f, a->dst_handle);
    long r = src && dst ? 0 : -C3_ENOENT;
    if (!r && a->flags) {
        struct wait w = { .obj = &src, .points = &a->src_point, .n = 1, .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE };
        r = sleep_until(wait_done, &w, UINT64_MAX);
    }
    if (!r) {
        struct gpu_fence *fences[SYNC_FILE_FENCES];
        gpu_lock();
        int n = fences_of(src, a->src_point, fences, SYNC_FILE_FENCES);
        gpu_unlock();
        if (n < 0) {
            r = n == -C3_ENOENT ? -C3_EINVAL : n;
        } else {
            r = attach(dst, a->dst_point, fences, n);
            while (n) gpu_fence_unref(fences[--n]);
        }
    }
    if (src) syncobj_unref(src);
    if (dst) syncobj_unref(dst);
    return r;
}

static long handle_to_fd(struct gpu_file *f, struct proc *p, struct drm_syncobj_handle *a)
{
    if (a->pad || (a->flags & ~(uint32_t)DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE)) return -C3_EINVAL;
    struct gpu_syncobj *s = handle_get(f, a->handle);
    if (!s) return -C3_ENOENT;
    int fd;
    if (a->flags) {                             /* a sync file of what is there now */
        struct gpu_fence *fences[SYNC_FILE_FENCES] = { 0 };
        gpu_lock();
        int n = fences_of(s, 0, fences, SYNC_FILE_FENCES);
        gpu_unlock();
        if (n < 0) {
            fd = n == -C3_ENOENT ? -C3_EINVAL : n;
        } else {
            fd = sync_file_fd(p, fences, (uint32_t)n, PFD_CLOEXEC, true);
            while (n) gpu_fence_unref(fences[--n]);
        }
        syncobj_unref(s);
    } else {                                    /* the syncobj itself: the descriptor takes our reference */
        fd = proc_fd_install(p, &syncobj_ops, s);
        if (fd < 0) syncobj_unref(s);
        else proc_slot(p, fd)->flags |= PFD_CLOEXEC;
    }
    if (fd < 0) return fd;
    a->fd = fd;
    return 0;
}

static long fd_to_handle(struct gpu_file *f, struct proc *p, struct drm_syncobj_handle *a)
{
    if (a->pad || (a->flags & ~(uint32_t)DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE)) return -C3_EINVAL;
    if (a->flags) {                             /* a sync file's fences into the syncobj of 'handle' */
        struct gpu_syncobj *s = handle_get(f, a->handle);
        if (!s) return -C3_ENOENT;
        struct sync_file *x = gpu_fd_object(p, a->fd, &sync_file_ops);
        long r = x ? attach(s, 0, x->fence, (int)x->n) : -C3_EINVAL;
        if (x) sync_file_unref(x);
        syncobj_unref(s);
        return r;
    }
    struct gpu_syncobj *s = gpu_fd_object(p, a->fd, &syncobj_ops);
    if (!s) return -C3_EINVAL;
    int handle = handle_add(f, s);
    if (handle < 0) return handle;
    a->handle = (uint32_t)handle;
    return 0;
}

long gpu_sync_ioctl(struct gpu_file *f, unsigned nr, void *arg, struct proc *p)
{
    switch (nr) {
    case DRM_NR_SYNCOBJ_CREATE: {
        struct drm_syncobj_create *a = arg;
        if (a->flags & ~(uint32_t)DRM_SYNCOBJ_CREATE_SIGNALED) return -C3_EINVAL;
        struct gpu_syncobj *s = syncobj_new();
        if (!s) return -C3_ENOMEM;
        if (a->flags) s->present = true;
        int handle = handle_add(f, s);
        if (handle < 0) return handle;
        a->handle = (uint32_t)handle;
        return 0;
    }
    case DRM_NR_SYNCOBJ_DESTROY: {
        const struct drm_syncobj_destroy *a = arg;
        return a->pad ? -C3_EINVAL : handle_destroy(f, a->handle);
    }
    case DRM_NR_SYNCOBJ_HANDLE_TO_FD:   return handle_to_fd(f, p, arg);
    case DRM_NR_SYNCOBJ_FD_TO_HANDLE:   return fd_to_handle(f, p, arg);
    case DRM_NR_SYNCOBJ_TRANSFER:       return transfer(f, p, arg);
    case DRM_NR_SYNCOBJ_WAIT: {
        struct drm_syncobj_wait *a = arg;
        return wait_ioctl(f, p, a->handles, 0, a->count_handles, a->timeout_nsec, a->flags, &a->first_signaled);
    }
    case DRM_NR_SYNCOBJ_TIMELINE_WAIT: {
        struct drm_syncobj_timeline_wait *a = arg;
        return wait_ioctl(f, p, a->handles, a->points, a->count_handles, a->timeout_nsec, a->flags, &a->first_signaled);
    }
    case DRM_NR_SYNCOBJ_RESET:
    case DRM_NR_SYNCOBJ_SIGNAL: {
        const struct drm_syncobj_array *a = arg;
        return a->pad ? -C3_EINVAL : on_each(f, p, nr, a->handles, 0, a->count_handles, 0);
    }
    case DRM_NR_SYNCOBJ_TIMELINE_SIGNAL:
    case DRM_NR_SYNCOBJ_QUERY: {
        const struct drm_syncobj_timeline_array *a = arg;
        uint32_t known = nr == DRM_NR_SYNCOBJ_QUERY ? DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED : 0;
        if (a->flags & ~known) return -C3_EINVAL;
        return on_each(f, p, nr, a->handles, a->points, a->count_handles, a->flags);
    }
    default:
        return -C3_ENOTTY;
    }
}
