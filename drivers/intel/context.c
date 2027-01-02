/* context.h. The calls and their errors follow Linux's i915 (NOTICE.md). On hardware: "State" in docs/graphics/intel-render-design.md. */
#include <stddef.h>
#include <string.h>
#include "context.h"
#include "ppgtt.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"

#define MAX_EXTENSIONS  16

void igd_contexts_init(struct igd_contexts *c)
{
    c->context[0] = (struct igd_context){ .used = 1, .recoverable = 1 };
}

/* The engines a context may name are the ones the engine query reports: render and copy, instance 0 */
static long set_engines(const struct igd_mem *mem, struct igd_context *ctx,
                        const struct drm_i915_gem_context_param *param, struct proc *p)
{
    uint32_t head = sizeof(struct i915_context_param_engines);
    if (param->size < head || (param->size - head) % sizeof(struct i915_engine_class_instance)) return -C3_EINVAL;
    uint32_t n = (param->size - head) / sizeof(struct i915_engine_class_instance);
    if (!n || n > IGD_CONTEXT_ENGINES) return -C3_EINVAL;
    struct i915_context_param_engines h;
    struct i915_engine_class_instance e[IGD_CONTEXT_ENGINES];
    if (mem->from_user(p, &h, param->value, sizeof(h)) || mem->from_user(p, e, param->value + head, n * sizeof(e[0])))
        return -C3_EFAULT;
    if (h.extensions) return -C3_EINVAL;                /* load balancing and bonding: not there */
    for (uint32_t i = 0; i < n; i++) {
        if (e[i].engine_instance ||
            (e[i].engine_class != I915_ENGINE_CLASS_RENDER && e[i].engine_class != I915_ENGINE_CLASS_COPY))
            return -C3_ENOENT;
        ctx->engine_class[i] = (uint8_t)e[i].engine_class;
    }
    ctx->engines = (uint8_t)n;
    return 0;
}

/* One parameter of a context that exists, or of one being made ('creating'), which alone may get an engine map */
static long set_param(const struct igd_mem *mem, struct igd_context *ctx,
                      const struct drm_i915_gem_context_param *param, bool creating, struct proc *p)
{
    if (param->param == I915_CONTEXT_PARAM_ENGINES) return creating ? set_engines(mem, ctx, param, p) : -C3_EINVAL;
    if (param->size) return -C3_EINVAL;
    switch (param->param) {
    case I915_CONTEXT_PARAM_RECOVERABLE:
        ctx->recoverable = param->value != 0;
        return 0;
    case I915_CONTEXT_PARAM_PRIORITY:
        return -C3_ENODEV;              /* no scheduler: as i915 without priority scheduling */
    case I915_CONTEXT_PARAM_PROTECTED_CONTENT:
        return param->value ? -C3_ENODEV : 0;
    default:
        return -C3_EINVAL;
    }
}

/* The context a creation describes: its flags and the parameters in its chain of extensions */
static long describe(const struct igd_mem *mem, const struct drm_i915_gem_context_create_ext *a,
                     struct igd_context *ctx, struct proc *p)
{
    *ctx = (struct igd_context){ .used = 1, .recoverable = 1 };
    if (a->flags & ~(I915_CONTEXT_CREATE_FLAGS_USE_EXTENSIONS | I915_CONTEXT_CREATE_FLAGS_SINGLE_TIMELINE))
        return -C3_EINVAL;
    uint64_t at = a->flags & I915_CONTEXT_CREATE_FLAGS_USE_EXTENSIONS ? a->extensions : 0;
    for (int i = 0; at; i++) {
        if (i == MAX_EXTENSIONS) return -C3_E2BIG;
        struct drm_i915_gem_context_create_ext_setparam s;
        if (mem->from_user(p, &s, at, sizeof(s))) return -C3_EFAULT;
        if (s.base.name != I915_CONTEXT_CREATE_EXT_SETPARAM || s.base.flags || s.base.rsvd[0] || s.base.rsvd[1] ||
            s.base.rsvd[2] || s.base.rsvd[3] || s.param.ctx_id)
            return -C3_EINVAL;
        long r = set_param(mem, ctx, &s.param, true, p);
        if (r) return r;
        at = s.base.next_extension;
    }
    return 0;
}

/* Lock held. NULL when there is no context of this id. */
static struct igd_context *find(struct igd_contexts *c, uint32_t id)
{
    return id <= IGD_CONTEXTS && c->context[id].used ? &c->context[id] : NULL;
}

long igd_context_engine(const struct igd_mem *mem, struct igd_contexts *c, uint32_t id, uint32_t ring,
                        uint8_t *engine_class)
{
    long r = 0;
    mem->lock(mem->ctx);
    const struct igd_context *ctx = find(c, id);
    if (!ctx)
        r = -C3_ENOENT;
    else if (ctx->engines) {
        if (ring < ctx->engines) *engine_class = ctx->engine_class[ring];
        else r = -C3_EINVAL;
    } else if (ring == I915_EXEC_DEFAULT || ring == I915_EXEC_RENDER)
        *engine_class = I915_ENGINE_CLASS_RENDER;
    else if (ring == I915_EXEC_BLT)
        *engine_class = I915_ENGINE_CLASS_COPY;
    else
        r = -C3_EINVAL;
    mem->unlock(mem->ctx);
    return r;
}

static long create(const struct igd_mem *mem, struct igd_contexts *c, struct drm_i915_gem_context_create_ext *a,
                   struct proc *p)
{
    struct igd_context made;
    long r = describe(mem, a, &made, p);        /* reads the program's memory, so before the lock */
    if (r) return r;
    r = -C3_ENOMEM;
    mem->lock(mem->ctx);
    for (uint32_t id = 1; id <= IGD_CONTEXTS; id++)
        if (!c->context[id].used) {
            c->context[id] = made;
            a->ctx_id = id;
            r = 0;
            break;
        }
    mem->unlock(mem->ctx);
    return r;
}

static long destroy(const struct igd_mem *mem, struct igd_contexts *c, const struct drm_i915_gem_context_destroy *a)
{
    if (a->pad) return -C3_EINVAL;
    mem->lock(mem->ctx);
    struct igd_context *ctx = a->ctx_id ? find(c, a->ctx_id) : NULL;    /* context 0 stays */
    if (ctx) ctx->used = 0;
    mem->unlock(mem->ctx);
    return ctx ? 0 : -C3_ENOENT;
}

static long setparam(const struct igd_mem *mem, struct igd_contexts *c,
                     const struct drm_i915_gem_context_param *a, struct proc *p)
{
    mem->lock(mem->ctx);
    struct igd_context *ctx = find(c, a->ctx_id);
    /* an existing context takes no parameter that reads the program's memory */
    long r = ctx ? set_param(mem, ctx, a, false, p) : -C3_ENOENT;
    mem->unlock(mem->ctx);
    return r;
}

static long getparam(const struct igd_mem *mem, struct igd_contexts *c, struct drm_i915_gem_context_param *a)
{
    long r = 0;
    mem->lock(mem->ctx);
    const struct igd_context *ctx = find(c, a->ctx_id);
    if (!ctx)
        r = -C3_ENOENT;
    else if (a->param == I915_CONTEXT_PARAM_GTT_SIZE)
        a->value = PPGTT_LIMIT;
    else if (a->param == I915_CONTEXT_PARAM_RECOVERABLE)
        a->value = ctx->recoverable;
    else
        r = -C3_EINVAL;                 /* the VM too: a context cannot be given another address space */
    mem->unlock(mem->ctx);
    if (!r) a->size = 0;
    return r;
}

/* All zero: the engine knows what it lost, and render.c adds that. */
static long reset_stats(const struct igd_mem *mem, struct igd_contexts *c, struct drm_i915_reset_stats *a)
{
    if (a->flags || a->pad) return -C3_EINVAL;
    mem->lock(mem->ctx);
    bool there = find(c, a->ctx_id) != NULL;
    mem->unlock(mem->ctx);
    if (!there) return -C3_ENOENT;
    a->reset_count = a->batch_active = a->batch_pending = 0;
    return 0;
}

long igd_context_ioctl(const struct igd_mem *mem, struct igd_contexts *c, unsigned nr, void *arg, struct proc *p)
{
    switch (nr) {
    case I915_NR_GEM_CONTEXT_CREATE:    return create(mem, c, arg, p);  /* the short form leaves the rest 0 */
    case I915_NR_GEM_CONTEXT_DESTROY:   return destroy(mem, c, arg);
    case I915_NR_GEM_CONTEXT_SETPARAM:  return setparam(mem, c, arg, p);
    case I915_NR_GEM_CONTEXT_GETPARAM:  return getparam(mem, c, arg);
    case I915_NR_GET_RESET_STATS:       return reset_stats(mem, c, arg);
    default:                            return -C3_ENOTTY;
    }
}
