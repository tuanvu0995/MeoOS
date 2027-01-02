/* render.h. On hardware: "State" in docs/graphics/intel-render-design.md. */
#include <stddef.h>
#include <string.h>
#include "render.h"
#include "context.h"
#include "execbuf.h"
#include "ppgtt.h"
#include "query.h"
#include "turns.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"

#define DEFAULT_LIMIT   (192u << 20)            /* the core's own limit of mapped bytes per file: never below it */

struct render_bo;

/* A buffer at an address of one file. A buffer passed on to other files (PRIME) can have one in each. */
struct binding {
    struct render_bo *bo;
    struct render_file *file;
    uint64_t va;
    struct binding *next_in_file, *next_of_bo;
};

struct render_file {
    struct ppgtt vm;
    struct binding *binds;
    struct igd_contexts contexts;       /* all in the one address space */
    void *fixed;                        /* the kernel's batch in this address space, or NULL */
    uint64_t fixed_at;
};

struct render_bo {
    struct gpu_bo base;                         /* first */
    void **page;
    uint32_t pages;
    struct binding *binds;
    uint32_t owner;                             /* whose memory it counts as */
};

/* 'lock' of the machine guards every list of bindings and every address space. A file and a buffer can go in
 * either order, so a binding is in both lists and whoever goes first takes it out of both. */
static const struct igd_mem *mem;
static const struct igd_gpu_info *chip;
static const struct igd_engine *engine;
static struct gpu_driver driver;
/* GPU memory by program ('lock' held): one program has at most a quarter of the RAM, and never less than the
 * smallest useful amount */
static struct igd_turns holdings;
static uint64_t program_bytes;
static const uint32_t *fixed_words;
static uint32_t fixed_n;
static uint64_t fixed_va;

static bool ready(void) { return mem != NULL; }

static bool lost(void) { return engine && engine->lost && engine->lost(engine->ctx); }

/* The machine as given, but for its pages: they are counted, and a lost GPU gives none back. It may still reach any
 * page it was ever given, through a page table, a cached translation or a command it has read. */
static const struct igd_mem *machine;
static struct igd_mem own;
static uint32_t pages_held;

static void *own_page(void *ctx)
{
    void *page = machine->page(ctx);
    if (page) __atomic_add_fetch(&pages_held, 1, __ATOMIC_RELAXED);
    return page;
}

static void own_page_free(void *ctx, void *page)
{
    if (lost()) return;
    __atomic_sub_fetch(&pages_held, 1, __ATOMIC_RELAXED);
    machine->page_free(ctx, page);
}

uint32_t igd_render_pages(void) { return __atomic_load_n(&pages_held, __ATOMIC_RELAXED); }

static int render_open(struct gpu_file *f, void **priv)
{
    if (lost()) return -C3_EIO;                 /* so that nothing new is kept until the restart */
    struct render_file *r = mem->alloc(mem->ctx, sizeof(*r));
    if (!r) return -C3_ENOMEM;
    memset(r, 0, sizeof(*r));
    igd_contexts_init(&r->contexts);
    int err = ppgtt_init(&r->vm, mem);
    if (err) {
        mem->free(mem->ctx, r);
        return err;
    }
    if (fixed_n) {
        r->fixed = mem->page(mem->ctx);
        err = -C3_ENOMEM;
        if (r->fixed) {
            memcpy(r->fixed, fixed_words, fixed_n * sizeof(*fixed_words));
            mem->flush(mem->ctx, r->fixed, RENDER_PAGE);
            err = ppgtt_bind(&r->vm, fixed_va, &r->fixed, 1, PPGTT_WB);
        }
        if (err) {
            ppgtt_destroy(&r->vm);
            if (r->fixed) mem->page_free(mem->ctx, r->fixed);
            mem->free(mem->ctx, r);
            return err;
        }
        r->fixed_at = fixed_va;
    }
    *priv = r;
    return 0;
}

/* Take b out of both lists and free it. The mapping itself is the caller's to undo. Lock held. */
static void forget(struct binding *b)
{
    struct binding **link = &b->file->binds;
    while (*link != b) link = &(*link)->next_in_file;
    *link = b->next_in_file;
    link = &b->bo->binds;
    while (*link != b) link = &(*link)->next_of_bo;
    *link = b->next_of_bo;
    mem->free(mem->ctx, b);
}

static void unbind(struct binding *b)
{
    ppgtt_unbind(&b->file->vm, b->va, b->bo->pages);            /* invalidates before the pages are reused */
    forget(b);
}

/* The file's submissions have signalled. Its buffers may live on: they lose their place in this address space,
 * and nothing of them refers to the file any more. */
static void render_close(void *priv)
{
    struct render_file *r = priv;
    if (engine) engine->release(engine->ctx, r, IGD_ALL_CONTEXTS);
    mem->lock(mem->ctx);
    while (r->binds) unbind(r->binds);
    ppgtt_destroy(&r->vm);
    if (r->fixed) mem->page_free(mem->ctx, r->fixed);
    mem->unlock(mem->ctx);
    mem->free(mem->ctx, r);
}

/* PRIME and syncobjs are the core's (struct gpu_driver.features); nothing else is offered yet */
static long get_cap(void *priv, uint64_t capability, uint64_t *value) { return -C3_EINVAL; }

static void bo_release(struct render_bo *bo)
{
    for (uint32_t i = 0; bo->page && i < bo->pages; i++)
        if (bo->page[i]) mem->page_free(mem->ctx, bo->page[i]);
    if (bo->page) mem->free(mem->ctx, bo->page);
    mem->lock(mem->ctx);
    turns_give(&holdings, bo->owner, (uint64_t)bo->pages * RENDER_PAGE);
    mem->unlock(mem->ctx);
    mem->free(mem->ctx, bo);
}

static long gem_create(struct gpu_file *f, struct drm_i915_gem_create *c)
{
    if (lost()) return -C3_EIO;
    if (!c->size || c->size > driver.max_file_bytes) return -C3_EINVAL;
    uint64_t size = (c->size + RENDER_PAGE - 1) & ~(uint64_t)(RENDER_PAGE - 1);
    if (size / RENDER_PAGE > UINT32_MAX) return -C3_EINVAL;
    struct render_bo *bo = mem->alloc(mem->ctx, sizeof(*bo));
    if (!bo) return -C3_ENOMEM;
    memset(bo, 0, sizeof(*bo));
    bo->pages = (uint32_t)(size / RENDER_PAGE);
    bo->base.size = bo->base.map_size = size;
    bo->owner = mem->owner ? mem->owner(mem->ctx) : 0;
    mem->lock(mem->ctx);
    bool within = turns_take(&holdings, bo->owner, size, program_bytes);
    mem->unlock(mem->ctx);
    if (!within) {
        mem->free(mem->ctx, bo);
        return -C3_ENOMEM;
    }
    bo->page = mem->alloc(mem->ctx, bo->pages * sizeof(*bo->page));
    if (bo->page) memset(bo->page, 0, bo->pages * sizeof(*bo->page));
    for (uint32_t i = 0; bo->page && i < bo->pages; i++)
        if (!(bo->page[i] = mem->page(mem->ctx))) {     /* zeroed: nobody's old data reaches the program */
            bo_release(bo);
            return -C3_ENOMEM;
        }
    int handle = bo->page ? gpu_bo_add(f, &bo->base) : -C3_ENOMEM;
    if (handle < 0) {
        bo_release(bo);
        return handle;
    }
    c->handle = (uint32_t)handle;
    c->size = size;
    return 0;
}

/* GEM_CREATE with extensions. There is one memory region, the RAM; what Gen12 has no way to do is refused. */
static long gem_create_ext(struct gpu_file *f, const struct drm_i915_gem_create_ext *a, void *arg, struct proc *p)
{
    if (a->flags) return -C3_EINVAL;                /* CPU access to VRAM: there is none */
    uint64_t at = a->extensions;
    for (int i = 0; at; i++) {
        struct drm_i915_gem_create_ext_memory_regions m;
        struct drm_i915_gem_memory_class_instance region;
        if (i) return -C3_EINVAL;                   /* one extension is known here, and only once */
        if (mem->from_user(p, &m.base, at, sizeof(m.base))) return -C3_EFAULT;
        if (m.base.name == I915_GEM_CREATE_EXT_PROTECTED_CONTENT || m.base.name == I915_GEM_CREATE_EXT_SET_PAT)
            return -C3_ENODEV;
        if (m.base.name != I915_GEM_CREATE_EXT_MEMORY_REGIONS || m.base.flags) return -C3_EINVAL;
        if (mem->from_user(p, &m, at, sizeof(m))) return -C3_EFAULT;
        if (m.pad || m.num_regions != 1) return -C3_EINVAL;
        if (mem->from_user(p, &region, m.regions, sizeof(region))) return -C3_EFAULT;
        if (region.memory_class != I915_MEMORY_CLASS_SYSTEM || region.memory_instance) return -C3_EINVAL;
        at = m.base.next_extension;
    }
    struct drm_i915_gem_create c = { .size = a->size };
    long r = gem_create(f, &c);
    if (!r) *(struct drm_i915_gem_create *)arg = c;     /* size and handle are where GEM_CREATE has them */
    return r;
}

/* The mmap type is also the buffer's caching kind, which is chosen once: GEM_CREATE leaves it open, and this call
 * or the first mapping (write-back) fixes it. The GPU's own page table entries stay write-back either way: the CPU's
 * accesses are coherent with the shared cache (docs/graphics/intel-render-design.md, "Caching"). */
static long gem_mmap_offset(struct gpu_file *f, struct drm_i915_gem_mmap_offset *m)
{
    if (m->pad || m->extensions) return -C3_EINVAL;
    if (m->flags != I915_MMAP_OFFSET_WB && m->flags != I915_MMAP_OFFSET_WC) return -C3_EINVAL;
    struct gpu_bo *bo = gpu_bo_get(f, m->handle);
    if (!bo) return -C3_ENOENT;
    long r = gpu_bo_set_cache(bo, m->flags == I915_MMAP_OFFSET_WC ? GPU_CACHE_WC : GPU_CACHE_WB);
    gpu_bo_put(bo);
    if (!r) m->offset = (uint64_t)m->handle << 32;
    return r;
}

/* The context calls (context.c), and what the engine has to hear of them or add to them */
static long context_ioctl(struct gpu_file *f, struct render_file *r, unsigned nr, void *arg, struct proc *p)
{
    long err = igd_context_ioctl(mem, &r->contexts, nr, arg, p);
    if (err || !engine) return err;
    if (nr == I915_NR_GEM_CONTEXT_DESTROY) {
        gpu_queue_drain(f);             /* the context is gone already: nothing new for it, then what is queued */
        engine->release(engine->ctx, r, ((struct drm_i915_gem_context_destroy *)arg)->ctx_id);
    }
    if (nr == I915_NR_GET_RESET_STATS) {
        struct drm_i915_reset_stats *stats = arg;
        stats->batch_active = engine->resets(engine->ctx, r, stats->ctx_id);
    }
    return 0;
}

/* Which registers i915 lets a program read is a list; the one Mesa asks for is the timestamp */
static long reg_read(struct drm_i915_reg_read *a, bool composer)
{
    if ((a->offset & ~(uint64_t)I915_REG_READ_8B_WA) != I915_REG_READ_TIMESTAMP) return -C3_EINVAL;
    if (!engine || !engine->timestamp) return -C3_ENODEV;
    return engine->timestamp(engine->ctx, composer, &a->val);
}

static long render_ioctl(struct gpu_file *f, void *priv, unsigned nr, void *arg, struct proc *p)
{
    /* Asked first: it takes the composer's lock, so no lock of the driver's may be held. For this call only. */
    bool composer = (nr == I915_NR_GEM_EXECBUFFER2 || nr == I915_NR_REG_READ) && gpu_file_composer(f);
    switch (nr) {
    case I915_NR_GEM_CREATE:
        return gem_create(f, arg);
    case I915_NR_GEM_CREATE_EXT:
        return gem_create_ext(f, arg, arg, p);
    case I915_NR_GEM_MMAP_OFFSET:
        return gem_mmap_offset(f, arg);
    case I915_NR_GEM_EXECBUFFER2:
        if (lost()) return -C3_EIO;             /* before it binds, which makes page tables */
        return igd_execbuffer(mem, engine, f, priv, &((struct render_file *)priv)->contexts, arg, p,
                              composer);
    case I915_NR_REG_READ:
        return reg_read(arg, composer);
    case I915_NR_GETPARAM:
    case I915_NR_QUERY:
        return igd_query_ioctl(mem, chip, nr, arg, p);
    default:
        return context_ioctl(f, priv, nr, arg, p);
    }
}

/* Lock held. 'b' is the buffer's binding in this file, or NULL. */
static int place(struct render_file *r, struct render_bo *bo, struct binding *b, uint64_t va)
{
    if (b && b->va == va) return 0;
    struct binding *fresh = NULL;
    if (!b) {
        fresh = mem->alloc(mem->ctx, sizeof(*fresh));
        if (!fresh) return -C3_ENOMEM;
    }
    int err = ppgtt_bind(&r->vm, va, bo->page, bo->pages, PPGTT_WB);    /* the new place first: it may overlap */
    if (err == -C3_EBUSY && b) {
        ppgtt_unbind(&r->vm, b->va, bo->pages);
        err = ppgtt_bind(&r->vm, va, bo->page, bo->pages, PPGTT_WB);
        if (err) forget(b);                                             /* bound nowhere now */
        else b->va = va;
        return err;
    }
    if (err) {
        if (fresh) mem->free(mem->ctx, fresh);
        return err;
    }
    if (b) {
        ppgtt_unbind(&r->vm, b->va, bo->pages);
        b->va = va;
        return 0;
    }
    *fresh = (struct binding){ .bo = bo, .file = r, .va = va, .next_in_file = r->binds, .next_of_bo = bo->binds };
    r->binds = bo->binds = fresh;
    return 0;
}

int igd_render_bind(void *priv, struct gpu_bo *base, uint64_t va)
{
    struct render_file *r = priv;
    struct render_bo *bo = (struct render_bo *)base;
    /* user space gives the canonical form: bits 63:48 repeat bit 47 */
    if ((uint64_t)((int64_t)(va << 16) >> 16) != va) return -C3_EINVAL;
    va &= PPGTT_LIMIT - 1;
    mem->lock(mem->ctx);
    struct binding *b = bo->binds;
    while (b && b->file != r) b = b->next_of_bo;
    int err = place(r, bo, b, va);
    mem->unlock(mem->ctx);
    return err;
}

static bool overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
    return a < b + bn * RENDER_PAGE && b < a + an * RENDER_PAGE;
}

/* Drop the file's bindings that are in the way of this submission: of a buffer that moves, or of another one at an
 * address one of these takes. Lock held. */
static void clear_the_way(struct render_file *r, struct gpu_bo *const *bos, const uint64_t *va, uint32_t n)
{
    for (struct binding *b = r->binds, *next; b; b = next) {
        next = b->next_in_file;
        bool stays = false, hit = false;
        for (uint32_t i = 0; i < n; i++) {
            const struct render_bo *bo = (const struct render_bo *)bos[i];
            uint64_t at = va[i] & (PPGTT_LIMIT - 1);
            if (b->bo == bo) {
                stays = b->va == at;
                hit = !stays;
                break;
            }
            hit |= overlap(b->va, b->bo->pages, at, bo->pages);
        }
        if (!stays && hit) unbind(b);
    }
}

int igd_render_place(void *priv, struct gpu_bo *const *bos, const uint64_t *va, uint32_t n, bool idle)
{
    struct render_file *r = priv;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t k = 0; k < i; k++)
            if (overlap(va[i] & (PPGTT_LIMIT - 1), ((struct render_bo *)bos[i])->pages,
                        va[k] & (PPGTT_LIMIT - 1), ((struct render_bo *)bos[k])->pages))
                return -C3_EINVAL;
    if (idle) {
        mem->lock(mem->ctx);
        clear_the_way(r, bos, va, n);
        mem->unlock(mem->ctx);
    }
    for (uint32_t i = 0; i < n; i++) {
        if (!idle) {                                    /* a running job may be reading where it is */
            mem->lock(mem->ctx);
            const struct binding *b = ((struct render_bo *)bos[i])->binds;
            while (b && b->file != r) b = b->next_of_bo;
            bool moves = b && b->va != (va[i] & (PPGTT_LIMIT - 1));
            mem->unlock(mem->ctx);
            if (moves) return -C3_EBUSY;
        }
        int err = igd_render_bind(priv, bos[i], va[i]);
        if (err) return err;
    }
    return 0;
}

uint64_t igd_render_root(void *priv) { return ppgtt_root_phys(&((struct render_file *)priv)->vm); }

void igd_render_fixed_batch(const uint32_t *words, uint32_t n, uint64_t va)
{
    fixed_words = words;
    fixed_n = n;
    fixed_va = va;
}

uint64_t igd_render_batch(void *priv, uint64_t program_batch)
{
    const struct render_file *r = priv;
    return r->fixed ? r->fixed_at : program_batch;
}

/* The last reference: no handle, mapping, descriptor or submission holds it. Files that bound it may be open. */
static void bo_free(struct gpu_bo *base)
{
    struct render_bo *bo = (struct render_bo *)base;
    mem->lock(mem->ctx);
    while (bo->binds) unbind(bo->binds);
    mem->unlock(mem->ctx);
    bo_release(bo);
}

static void *bo_page(struct gpu_bo *base, uint64_t off, enum gpu_cache *cache)
{
    *cache = GPU_CACHE_UNSET;
    return ((struct render_bo *)base)->page[off / RENDER_PAGE];
}

const struct gpu_driver *igd_render_driver(const struct igd_mem *m, const struct igd_gpu_info *info,
                                           const struct igd_engine *e)
{
    machine = m;
    own = *m;
    own.page = own_page;
    own.page_free = own_page_free;
    mem = &own;
    pages_held = 0;
    chip = info;
    engine = e;
    /* A file may map half of the RAM: programs and the file cache keep the rest */
    uint64_t half = m->ram / 2;
    memset(&holdings, 0, sizeof(holdings));
    program_bytes = m->ram / 4 > DEFAULT_LIMIT ? m->ram / 4 : DEFAULT_LIMIT;
    driver = (struct gpu_driver){
        .name = "i915", .major = 1, .features = GPU_FEATURE_SYNCOBJ | GPU_FEATURE_PRIME,
        .max_file_bytes = half > DEFAULT_LIMIT ? half : DEFAULT_LIMIT,
        .ready = ready, .open = render_open, .close = render_close, .get_cap = get_cap, .ioctl = render_ioctl,
        .bo_free = bo_free, .bo_page = bo_page, .pci = info->pci,
    };
    return &driver;
}
