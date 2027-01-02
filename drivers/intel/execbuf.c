/* execbuf.h. The checks and their errors follow Linux's i915 (NOTICE.md). On hardware: "State" in docs/graphics/intel-render-design.md. */
#include <stddef.h>
#include <string.h>
#include "execbuf.h"
#include "render.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"

#define MAX_BUFFERS     1024    /* the handles a file has */
#define MAX_FENCES      256     /* what one fence of the core takes */

#define OBJECT_FLAGS    (EXEC_OBJECT_WRITE | EXEC_OBJECT_SUPPORTS_48B_ADDRESS | EXEC_OBJECT_PINNED | \
                         EXEC_OBJECT_ASYNC | EXEC_OBJECT_CAPTURE)
#define EXEC_FLAGS      (I915_EXEC_RING_MASK | I915_EXEC_NO_RELOC | I915_EXEC_HANDLE_LUT | I915_EXEC_BATCH_FIRST | \
                         I915_EXEC_FENCE_ARRAY | I915_EXEC_USE_EXTENSIONS)

struct fence_ref { uint32_t handle, flags; uint64_t point; };

/* One submission as read from the program. All arrays are in one allocation behind it. */
struct work {
    uint32_t n, nfences;
    struct drm_i915_gem_exec_object2 *object;
    struct gpu_bo **bo;                     /* a reference each, NULL beyond the ones taken */
    uint64_t *va;
    uint32_t *handle, *hold;
    struct fence_ref *fence;
};

static struct work *work_new(const struct igd_mem *mem, uint32_t n)
{
    size_t size = sizeof(struct work) + MAX_FENCES * sizeof(struct fence_ref) +
                  n * (sizeof(struct drm_i915_gem_exec_object2) + sizeof(struct gpu_bo *) + sizeof(uint64_t) +
                       2 * sizeof(uint32_t));
    struct work *w = mem->alloc(mem->ctx, size);
    if (!w) return NULL;
    memset(w, 0, size);
    w->n = n;
    w->fence = (struct fence_ref *)(w + 1);
    w->object = (struct drm_i915_gem_exec_object2 *)(w->fence + MAX_FENCES);
    w->va = (uint64_t *)(w->object + n);
    w->bo = (struct gpu_bo **)(w->va + n);
    w->handle = (uint32_t *)(w->bo + n);
    w->hold = w->handle + n;
    return w;
}

static void work_free(const struct igd_mem *mem, struct work *w)
{
    for (uint32_t i = 0; i < w->n; i++)
        if (w->bo[i]) gpu_bo_put(w->bo[i]);
    mem->free(mem->ctx, w);
}

/* The buffers, each pinned by the program at an address of its choice: there are no relocations */
static long objects(const struct igd_mem *mem, struct gpu_file *f, struct work *w, uint64_t at, struct proc *p)
{
    if (mem->from_user(p, w->object, at, w->n * sizeof(*w->object))) return -C3_EFAULT;
    for (uint32_t i = 0; i < w->n; i++) {
        const struct drm_i915_gem_exec_object2 *o = &w->object[i];
        if ((o->flags & ~(uint64_t)OBJECT_FLAGS) || !(o->flags & EXEC_OBJECT_PINNED) || o->relocation_count ||
            (o->alignment & (o->alignment - 1)) || (o->alignment && (o->offset & (o->alignment - 1))))
            return -C3_EINVAL;
        for (uint32_t k = 0; k < i; k++)
            if (w->handle[k] == o->handle) return -C3_EINVAL;
        w->handle[i] = o->handle;
        w->bo[i] = gpu_bo_get(f, o->handle);
        if (!w->bo[i]) return -C3_ENOENT;
        if (!(o->flags & EXEC_OBJECT_SUPPORTS_48B_ADDRESS) &&
            (o->offset >= 1ull << 32 || w->bo[i]->size > (1ull << 32) - o->offset))
            return -C3_EINVAL;
        w->va[i] = o->offset;
        w->hold[i] = (o->flags & EXEC_OBJECT_WRITE ? GPU_HOLD_WRITE : 0) |
                     (o->flags & EXEC_OBJECT_ASYNC ? GPU_HOLD_ASYNC : 0);
    }
    return 0;
}

/* The GPU address of the first command, or -errno */
static long batch(const struct work *w, const struct drm_i915_gem_execbuffer2 *a, uint64_t *address)
{
    uint32_t i = a->flags & I915_EXEC_BATCH_FIRST ? 0 : w->n - 1;
    uint64_t size = w->bo[i]->size, start = a->batch_start_offset;
    if ((a->batch_start_offset | a->batch_len) & 7) return -C3_EINVAL;
    if (start >= size || a->batch_len > size - start) return -C3_EINVAL;
    if (w->object[i].flags & EXEC_OBJECT_WRITE) return -C3_EINVAL;          /* no self-modifying batch */
    *address = w->va[i] + start;
    return 0;
}

static long add_fence(struct work *w, uint32_t handle, uint32_t flags, uint64_t point)
{
    if (flags & ~(uint32_t)(I915_EXEC_FENCE_WAIT | I915_EXEC_FENCE_SIGNAL)) return -C3_EINVAL;
    w->fence[w->nfences++] = (struct fence_ref){ handle, flags, point };
    return 0;
}

/* 'count' syncobjs at 'handles', with their timeline points at 'values' (0: all binary) */
static long fence_list(const struct igd_mem *mem, struct work *w, uint64_t count, uint64_t handles, uint64_t values,
                       struct proc *p)
{
    if (count > MAX_FENCES - w->nfences) return -C3_EINVAL;
    for (uint64_t i = 0; i < count; i++) {
        struct drm_i915_gem_exec_fence e;
        uint64_t point = 0;
        if (mem->from_user(p, &e, handles + i * sizeof(e), sizeof(e)) ||
            (values && mem->from_user(p, &point, values + i * sizeof(point), sizeof(point))))
            return -C3_EFAULT;
        long r = add_fence(w, e.handle, e.flags, point);
        if (r) return r;
    }
    return 0;
}

/* The syncobjs to wait for and to signal: the array form, or the timeline extension. Both use the fields of the
 * long gone clip rectangles. */
static long fences(const struct igd_mem *mem, struct work *w, const struct drm_i915_gem_execbuffer2 *a,
                   struct proc *p)
{
    if (a->flags & I915_EXEC_FENCE_ARRAY) {
        if (a->flags & I915_EXEC_USE_EXTENSIONS) return -C3_EINVAL;
        return fence_list(mem, w, a->num_cliprects, a->cliprects_ptr, 0, p);
    }
    if (a->num_cliprects) return -C3_EINVAL;
    if (!(a->flags & I915_EXEC_USE_EXTENSIONS)) return a->cliprects_ptr ? -C3_EINVAL : 0;
    if (!a->cliprects_ptr) return 0;
    struct drm_i915_gem_execbuffer_ext_timeline_fences t;
    if (mem->from_user(p, &t, a->cliprects_ptr, sizeof(t))) return -C3_EFAULT;
    /* there is one kind of extension, so a chain of two has one twice */
    if (t.base.name != DRM_I915_GEM_EXECBUFFER_EXT_TIMELINE_FENCES || t.base.next_extension || t.base.flags ||
        t.base.rsvd[0] || t.base.rsvd[1] || t.base.rsvd[2] || t.base.rsvd[3])
        return -C3_EINVAL;
    return fence_list(mem, w, t.fence_count, t.handles_ptr, t.values_ptr, p);
}

/* ---- where the time goes ---- */

#define TIMES_US 5000000u                       /* one report of each kind in this time */

enum { T_BEGIN, T_PREPARED, T_PLACED, T_POINTS };

static struct { struct igd_submit_times sum; uint64_t since; } spent[2];       /* [1]: the composer's; mem->lock */

static void mark(const struct igd_mem *mem, uint64_t *at, int point)
{
    if (mem->time_us) at[point] = mem->time_us(mem->ctx);
}

/* ---- the job, as the core's queue runs it ---- */

struct queued {
    struct igd_job job;
    const struct igd_mem *mem;
    const struct igd_engine *engine;
    uint32_t prepare_us, place_us;              /* spent in the ioctl */
};
_Static_assert(sizeof(struct queued) <= GPU_JOB_DATA, "the job does not fit the queue's");

static int job_start(void *ctx, const void *data, struct gpu_fence *fence)
{
    const struct queued *q = data;
    return q->engine->submit(q->engine->ctx, &q->job, fence);
}

static bool job_finish(void *ctx)
{
    const struct igd_engine *engine = ctx;
    return engine->finish(engine->ctx);
}

/* One submission that ran to its end */
static void job_done(void *ctx, const void *data, bool composer, uint64_t queued_us, uint64_t start_us,
                     uint64_t run_us)
{
    const struct queued *q = data;
    const struct igd_mem *mem = q->mem;
    if (!mem->time_us || !mem->times) return;
    uint64_t now = mem->time_us(mem->ctx);
    struct igd_submit_times report = { 0 };
    mem->lock(mem->ctx);
    struct igd_submit_times *t = &spent[composer].sum;
    if (!t->jobs++) spent[composer].since = now;
    t->prepare_us += q->prepare_us;
    t->place_us += q->place_us;
    t->deps_us += queued_us;
    t->queue_us += start_us;
    t->run_us += run_us;
    uint64_t all = q->prepare_us + q->place_us + queued_us + start_us + run_us;
    if (all > t->longest_us) t->longest_us = (uint32_t)all;
    if (now > spent[composer].since && now - spent[composer].since >= TIMES_US) {
        report = *t;
        *t = (struct igd_submit_times){ 0 };
    }
    mem->unlock(mem->ctx);
    if (report.jobs) mem->times(mem->ctx, composer, &report);
}

static const struct gpu_job_ops job_ops = { .start = job_start, .finish = job_finish, .done = job_done };

/* Queue the job, in the order the core asks for: what it waits for, then its buffers, then what it signals.
 * Whatever fails before it is queued, the fence ends as not done and no syncobj changes. */
static long submit(struct gpu_file *f, const struct work *w, struct queued *q)
{
    const struct igd_engine *engine = q->engine;
    struct gpu_fence *fence = gpu_fence_new(f);
    if (!fence) return -C3_ENOMEM;
    long r = 0;
    for (uint32_t i = 0; !r && i < w->nfences; i++)
        if (w->fence[i].flags & I915_EXEC_FENCE_WAIT)
            r = gpu_fence_waits_for(fence, w->fence[i].handle, w->fence[i].point);
    if (!r) r = gpu_fence_hold(fence, w->handle, w->hold, w->n);
    for (uint32_t i = 0; !r && i < w->nfences; i++)
        if (w->fence[i].flags & I915_EXEC_FENCE_SIGNAL)
            r = gpu_fence_signals(fence, w->fence[i].handle, w->fence[i].point);
    int wait = 0;
    if (!r && engine->admit) {
        wait = engine->admit(engine->ctx, &q->job);
        if (wait < 0) r = wait;
    }
    if (r) {
        gpu_fence_publish(fence, false);            /* before the fence can signal and go */
        gpu_fence_signal(fence, false);
        return r;
    }
    struct gpu_job job = { .ops = &job_ops, .ctx = (void *)engine, .file = f, .owner = q->job.owner,
                           .composer = q->job.composer, .data = q, .size = sizeof(*q) };
    return gpu_queue_push(fence, &job, wait);
}

long igd_execbuffer(const struct igd_mem *mem, const struct igd_engine *engine, struct gpu_file *f, void *render,
                    struct igd_contexts *contexts, const struct drm_i915_gem_execbuffer2 *a, struct proc *p,
                    bool composer)
{
    if ((a->flags & ~(uint64_t)EXEC_FLAGS) || a->DR1 || a->DR4 || a->rsvd2 || a->rsvd1 >> 32 || !a->buffer_count ||
        a->buffer_count > MAX_BUFFERS)
        return -C3_EINVAL;
    uint64_t at[T_POINTS] = { 0 };
    mark(mem, at, T_BEGIN);
    struct queued q = { .mem = mem, .engine = engine };
    q.job = (struct igd_job){ .file = render, .context = (uint32_t)a->rsvd1, .pml4 = igd_render_root(render),
                              .owner = mem->owner ? mem->owner(mem->ctx) : 0, .composer = composer };
    long r = igd_context_engine(mem, contexts, q.job.context, a->flags & I915_EXEC_RING_MASK, &q.job.engine_class);
    if (r) return r;
    struct work *w = work_new(mem, a->buffer_count);
    if (!w) return -C3_ENOMEM;
    r = objects(mem, f, w, a->buffers_ptr, p);
    if (!r) r = batch(w, a, &q.job.batch);
    if (!r) q.job.batch = igd_render_batch(render, q.job.batch);
    if (!r) r = fences(mem, w, a, p);
    mark(mem, at, T_PREPARED);
    if (!r) {
        bool queued = engine && gpu_queue_busy(f);
        bool idle = !queued && (!engine || !engine->busy(engine->ctx, q.job.pml4));
        r = igd_render_place(render, w->bo, w->va, w->n, idle);
        if (r == -C3_EBUSY && queued) {         /* an address is taken over: after what is queued, as i915 does */
            gpu_queue_drain(f);
            r = igd_render_place(render, w->bo, w->va, w->n, !engine->busy(engine->ctx, q.job.pml4));
        }
    }
    mark(mem, at, T_PLACED);
    q.prepare_us = (uint32_t)(at[T_PREPARED] - at[T_BEGIN]);
    q.place_us = (uint32_t)(at[T_PLACED] - at[T_PREPARED]);
    if (!r) r = engine ? submit(f, w, &q) : -C3_ENODEV;
    work_free(mem, w);
    return r;
}
