/* The Intel GPU memory code (drivers/intel/ppgtt.c, ggtt_range.c, render.c, query.c, context.c,
 * execbuf.c, lrc.c) against a mock machine: make -C
 * tests/host. The page tables are read back the way the GPU would, through "physical" addresses. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "test.h"
#include "c3os_syscall.h"
#include "gpu_abi.h"
#include "ggtt_range.h"
#include "ppgtt.h"
#include "context.h"
#include "execbuf.h"
#include "lrc.h"
#include "gt.h"
#include "chip.h"
#include "render.h"

/* ---- the machine ---- */

#define POOL        4096
#define PHYS(i)     (0x100000000ull + (uint64_t)(i) * RENDER_PAGE)

static void *pool[POOL];
static int live_pages, live_allocs, fail_after = -1, invalidations, locked;
static uint64_t cached[64];                     /* what the GPU still remembers: pages and tables it walked */
static int ncached, pages_freed_while_cached;

static void remember(uint64_t phys)
{
    if (ncached < 64) cached[ncached++] = phys;
}

static bool fail(void) { return fail_after >= 0 && fail_after-- == 0; }

static void *m_page(void *ctx)
{
    if (fail()) return NULL;
    for (int i = 0; i < POOL; i++)
        if (!pool[i]) {
            pool[i] = aligned_alloc(RENDER_PAGE, RENDER_PAGE);
            memset(pool[i], 0, RENDER_PAGE);
            live_pages++;
            return pool[i];
        }
    return NULL;
}
static int find(const void *p) { for (int i = 0; i < POOL; i++) if (pool[i] == p) return i; return -1; }
static void m_page_free(void *ctx, void *p)
{
    int i = find(p);
    CHECK(i >= 0);
    if (i < 0) return;
    for (int k = 0; k < ncached; k++)
        if (cached[k] == PHYS(i)) pages_freed_while_cached++;
    free(pool[i]);
    pool[i] = NULL;
    live_pages--;
}
static uint64_t m_phys(void *ctx, const void *p) { return PHYS(find(p)); }
static const void *flushed[16];                 /* the last flushes, for test_tables() */
static size_t flushed_size[16];
static int flushes;
static void m_flush(void *ctx, const void *at, size_t n)
{
    if (flushes < 16) flushed[flushes] = at, flushed_size[flushes] = n;
    flushes++;
}
static void m_invalidate(void *ctx, uint64_t pml4) { ncached = 0; invalidations++; }
static void *m_alloc(void *ctx, size_t n) { if (fail()) return NULL; live_allocs++; return malloc(n); }
static void m_free(void *ctx, void *p) { live_allocs--; free(p); }
static void m_lock(void *ctx) { CHECK(!locked); locked = 1; }
static void m_unlock(void *ctx) { CHECK(locked); locked = 0; }
static uint32_t caller;                        /* which program asks */
static uint32_t m_owner(void *ctx) { return caller; }

/* "user memory" is the test's own; an address of 0 faults */
static int m_from_user(struct proc *p, void *dst, uint64_t at, size_t n)
{
    if (!at) return -C3_EFAULT;
    memcpy(dst, (const void *)(uintptr_t)at, n);
    return 0;
}
static int m_to_user(struct proc *p, uint64_t at, const void *src, size_t n)
{
    if (!at) return -C3_EFAULT;
    memcpy((void *)(uintptr_t)at, src, n);
    return 0;
}

#define RAM (1ull << 30)
static const struct igd_mem machine = { NULL, RAM, m_page, m_page_free, m_phys, m_flush, m_invalidate, m_alloc, m_free,
                                        m_lock, m_unlock, m_from_user, m_to_user, m_owner, NULL, NULL };
static const struct igd_gpu_info chip = { .device_id = 0x4c8b, .revision = 4, .subslices = 0x3, .eus = 0x0fff,
                                          .cs_timestamp_hz = 19200000 };

/* What the GPU finds at va: the leaf entry, or 0 if a table on the way is not present */
static uint64_t walk(uint64_t root, uint64_t va)
{
    uint64_t at = root;
    for (int l = 3; l >= 0; l--) {
        uint64_t *t = pool[(at - PHYS(0)) / RENDER_PAGE];
        uint64_t e = t[(va >> (12 + 9 * l)) & 511];
        if (!(e & PPGTT_PRESENT)) return 0;
        remember(at);
        if (!l) {
            remember(e & ~0xfffull);
            return e;
        }
        at = e & ~0xfffull;
    }
    return 0;
}

/* ---- the core (proc/gpu.c), as far as the driver calls it ---- */

#define HANDLES 8
static struct gpu_bo *handles[HANDLES];
static const struct gpu_driver *drv;
static void *priv;

int gpu_bo_add(struct gpu_file *f, struct gpu_bo *bo)
{
    for (int i = 0; i < HANDLES; i++)
        if (!handles[i]) {
            drv->bo_page(bo, 0, &bo->cache);                                /* as the core does */
            handles[i] = bo;
            bo->refs = 1;
            return i + 1;
        }
    return -C3_ENOMEM;
}
struct gpu_bo *gpu_bo_get(struct gpu_file *f, uint32_t h)
{
    if (!h || h > HANDLES || !handles[h - 1]) return NULL;
    handles[h - 1]->refs++;
    return handles[h - 1];
}
void gpu_bo_put(struct gpu_bo *bo) { if (!--bo->refs) drv->bo_free(bo); }
long gpu_bo_set_cache(struct gpu_bo *bo, enum gpu_cache cache)
{
    if (bo->cache == GPU_CACHE_UNSET) bo->cache = cache;
    return bo->cache == cache ? 0 : -C3_EINVAL;
}
static void gem_close(uint32_t h)
{
    struct gpu_bo *bo = handles[h - 1];
    handles[h - 1] = NULL;
    gpu_bo_put(bo);
}

static uint64_t clock_us;                       /* what a step costs in the test of the times; 0 elsewhere */
static uint32_t cost_copy, cost_deps, cost_submit, cost_run;

struct gpu_fence { int signals, ok, published; uint32_t nheld; };
static struct gpu_fence the_fence;
static char calls[512];                         /* one letter for each call, in order */
static int no_fence, hold_error, deps_error;
static uint32_t held[8], held_flags[8];

static void note(const char *what) { strcat(calls, what); }
struct gpu_fence *gpu_fence_new(struct gpu_file *f)
{
    note("n");
    if (no_fence) return NULL;
    the_fence = (struct gpu_fence){ 0 };
    return &the_fence;
}
int gpu_fence_waits_for(struct gpu_fence *x, uint32_t handle, uint64_t point)
{
    char s[32];
    snprintf(s, sizeof(s), "w%u.%u ", handle, (unsigned)point);
    note(s);
    return handle == 99 ? -C3_ENOENT : 0;
}
int gpu_fence_hold(struct gpu_fence *x, const uint32_t *handles, const uint32_t *flags, uint32_t n)
{
    note("h");
    if (hold_error) return hold_error;
    x->nheld = n;
    for (uint32_t i = 0; i < n && i < 8; i++) held[i] = handles[i], held_flags[i] = flags[i];
    return 0;
}
int gpu_fence_signals(struct gpu_fence *x, uint32_t handle, uint64_t point)
{
    char s[32];
    snprintf(s, sizeof(s), "s%u.%u ", handle, (unsigned)point);
    note(s);
    return handle == 99 ? -C3_ENOENT : 0;
}
long gpu_fence_wait_deps(struct gpu_fence *x) { note("d"); clock_us += cost_deps; return deps_error; }
void gpu_fence_publish(struct gpu_fence *x, bool submitted) { note(submitted ? "P" : "p"); x->published = submitted; }
void gpu_fence_signal(struct gpu_fence *x, bool ok) { note("S"); x->signals++; x->ok = ok; }

/* The core's job queue (proc/gpu_queue.c, its own test): here a pushed job runs at once. 'q' in the calls: queued
 * without a wait, 'W': the push waits for the start; queue_busy pretends that earlier jobs are still queued. */
static int queue_busy, drained;
bool gpu_queue_busy(const struct gpu_file *f) { return queue_busy; }
void gpu_queue_drain(const struct gpu_file *f) { drained++; queue_busy = 0; }
int gpu_queue_push(struct gpu_fence *fence, const struct gpu_job *job, bool wait)
{
    note(wait ? "W" : "q");
    if (!wait) gpu_fence_publish(fence, true);
    int err = job->ops->start(job->ctx, job->data, fence);
    if (wait) gpu_fence_publish(fence, !err);
    if (err) gpu_fence_signal(fence, false);
    else if (job->ops->finish(job->ctx) && job->ops->done)
        job->ops->done(job->ctx, job->data, job->composer, cost_deps, cost_submit, cost_run);
    return wait ? err : 0;
}

/* The core's answer about the composer (proc/gpu.c in the kernel): asked once, with no lock of the driver's held */
static bool composer_file;
static unsigned composer_asked;
bool gpu_file_composer(const struct gpu_file *f)
{
    CHECK(!locked);
    composer_asked++;
    return composer_file;
}

static struct igd_job job;
static int engine_error, engine_busy, finished;
static uint32_t released, release_count, resets_seen;
static const void *released_file;
static int e_submit(void *ctx, const struct igd_job *j, struct gpu_fence *fence)
{
    note("E");
    clock_us += cost_submit;
    job = *j;
    return engine_error;
}
static bool e_finish(void *ctx)
{
    CHECK(the_fence.published);                 /* or the core may free the fence under gpu_fence_publish() */
    clock_us += cost_run;
    finished++;
    return true;
}
static bool e_busy(void *ctx, uint64_t pml4) { return engine_busy; }
static void e_release(void *ctx, const void *file, uint32_t context)
{
    released_file = file;
    released = context;
    release_count++;
}
static uint32_t e_resets(void *ctx, const void *file, uint32_t context) { return resets_seen; }
static bool gpu_lost;
static bool e_lost(void *ctx) { return gpu_lost; }
static int admitted;                            /* admit()'s answer */
static int e_admit(void *ctx, struct igd_job *j) { return admitted; }
static const struct igd_engine mock_engine = { .admit = e_admit, .submit = e_submit, .finish = e_finish,
    .busy = e_busy, .release = e_release, .resets = e_resets, .lost = e_lost };

/* ---- tests ---- */

static void test_entries(void)
{
    SECTION("entry encodings");
    CHECK(ppgtt_pte(0x1234000, PPGTT_WB) == 0x1234003);
    CHECK(ppgtt_pte(0x1234000, PPGTT_WC) == 0x123400b);
    CHECK(ppgtt_pte(0x1234000, PPGTT_WT) == 0x1234013);
    CHECK(ppgtt_pte(0x1234000, PPGTT_UC) == 0x123401b);
    CHECK(ppgtt_pde(0x1234000) == 0x1234003);
}

static void test_tables(void)
{
    SECTION("bind, unbind, scratch");
    struct ppgtt vm;
    CHECK(ppgtt_init(&vm, &machine) == 0);
    int base = live_pages;
    uint64_t root = ppgtt_root_phys(&vm), scratch = walk(root, 0);
    CHECK(scratch && scratch == walk(root, PPGTT_LIMIT - RENDER_PAGE));    /* every address leads to scratch */

    void *page[3];
    for (int i = 0; i < 3; i++) page[i] = m_page(NULL);
    uint64_t va = 0x40000000ull - RENDER_PAGE;                              /* crosses a table of each low level */
    CHECK(ppgtt_bind(&vm, va, page, 3, PPGTT_WB) == 0);
    for (int i = 0; i < 3; i++)
        CHECK(walk(root, va + i * RENDER_PAGE) == ppgtt_pte(m_phys(NULL, page[i]), PPGTT_WB));
    CHECK(walk(root, va - RENDER_PAGE) == scratch && walk(root, va + 3 * RENDER_PAGE) == scratch);

    CHECK(ppgtt_bind(&vm, va + 2 * RENDER_PAGE, page, 1, PPGTT_WB) == -C3_EBUSY);
    CHECK(ppgtt_bind(&vm, va - RENDER_PAGE, page, 2, PPGTT_WB) == -C3_EBUSY);
    CHECK(walk(root, va - RENDER_PAGE) == scratch);                         /* all or nothing */
    CHECK(ppgtt_bind(&vm, va + 1, page, 1, PPGTT_WB) == -C3_EINVAL);
    CHECK(ppgtt_bind(&vm, PPGTT_LIMIT - RENDER_PAGE, page, 2, PPGTT_WB) == -C3_EINVAL);
    CHECK(ppgtt_bind(&vm, va, page, 0, PPGTT_WB) == -C3_EINVAL);
    CHECK(ppgtt_unbind(&vm, va, 4) == -C3_EINVAL);
    CHECK(walk(root, va) != scratch);

    int told = invalidations;
    CHECK(ppgtt_unbind(&vm, va, 3) == 0);
    CHECK(invalidations > told);
    for (int i = 0; i < 3; i++) CHECK(walk(root, va + i * RENDER_PAGE) == scratch);
    CHECK(live_pages == base + 3);                                          /* the tables went again */

    SECTION("the entries of one table are flushed together, and all of them");
    void *many[20];
    for (int i = 0; i < 20; i++) many[i] = m_page(NULL);
    uint64_t low = 0x40000000ull - 12 * RENDER_PAGE;                        /* 12 in one table, 8 in the next */
    CHECK(ppgtt_bind(&vm, low - RENDER_PAGE, page, 1, PPGTT_WB) == 0);      /* both tables are there already */
    CHECK(ppgtt_bind(&vm, low + 20 * RENDER_PAGE, page + 1, 1, PPGTT_WB) == 0);
    for (int on = 1; on >= 0; on--) {
        flushes = 0;
        CHECK((on ? ppgtt_bind(&vm, low, many, 20, PPGTT_WB) : ppgtt_unbind(&vm, low, 20)) == 0);
        CHECK(flushes == 2 && flushed_size[0] == 12 * 8 && flushed_size[1] == 8 * 8);
        const uint64_t *first = flushed[0], *second = flushed[1];
        for (int i = 0; i < 20; i++) {
            uint64_t want = on ? ppgtt_pte(m_phys(NULL, many[i]), PPGTT_WB) : scratch;
            CHECK((i < 12 ? first[i] : second[i - 12]) == want && walk(root, low + i * RENDER_PAGE) == want);
        }
    }
    CHECK(ppgtt_unbind(&vm, low - RENDER_PAGE, 1) == 0 && ppgtt_unbind(&vm, low + 20 * RENDER_PAGE, 1) == 0);
    for (int i = 0; i < 20; i++) m_page_free(NULL, many[i]);
    CHECK(live_pages == base + 3);

    SECTION("no memory in the middle of a bind");
    for (int k = 0; k < 12; k++) {
        fail_after = k;
        int r = ppgtt_bind(&vm, va, page, 3, PPGTT_WB);
        fail_after = -1;
        if (!r) { CHECK(ppgtt_unbind(&vm, va, 3) == 0); continue; }
        CHECK(r == -C3_ENOMEM && walk(root, va) == scratch && live_pages == base + 3);
    }
    ppgtt_destroy(&vm);
    for (int i = 0; i < 3; i++) m_page_free(NULL, page[i]);
    CHECK(live_pages == 0 && live_allocs == 0);
    for (int k = 0; k < 6; k++) {
        fail_after = k;
        CHECK(ppgtt_init(&vm, &machine) == -C3_ENOMEM);
        fail_after = -1;
        CHECK(live_pages == 0 && live_allocs == 0);
    }
}

static void test_ranges(void)
{
    SECTION("global GTT ranges");
    struct ggtt_ranges r;
    ggtt_ranges_init(&r, 0x100000, 0x200000);
    uint32_t a = ggtt_range_alloc(&r, 0x1000, 0), b = ggtt_range_alloc(&r, 0x1800, 0x10000);
    CHECK(a == 0x1ff000 && b == 0x1f0000);
    CHECK(ggtt_range_alloc(&r, 0x2000, 0) == 0x1fd000);                     /* the gap between them */
    CHECK(ggtt_range_alloc(&r, 0x200000, 0) == 0);
    CHECK(ggtt_range_reserve(&r, 0x100000, 0x80000) == 0);
    CHECK(ggtt_range_reserve(&r, 0x17f000, 0x2000) == -C3_EBUSY);
    CHECK(ggtt_range_alloc(&r, 0x70000, 0) == 0x180000);
    CHECK(ggtt_range_alloc(&r, 0x1000, 0) == 0x1fc000);
    CHECK(ggtt_range_free(&r, 0x180000) == 0 && ggtt_range_free(&r, 0x180000) == -C3_EINVAL);
    CHECK(ggtt_range_alloc(&r, 0x70000, 0) == 0x180000);
    CHECK(ggtt_range_alloc(&r, 0x1000, 0x3000) == 0);
}

static long create(uint64_t size, uint32_t *handle)
{
    struct drm_i915_gem_create c = { .size = size };
    long r = drv->ioctl(NULL, priv, I915_NR_GEM_CREATE, &c, NULL);
    *handle = c.handle;
    return r;
}

static const void *page_of(struct gpu_bo *bo, uint64_t off)
{
    enum gpu_cache cache = GPU_CACHE_UC;
    void *page = drv->bo_page(bo, off, &cache);
    CHECK(cache == GPU_CACHE_UNSET);
    return page;
}

static void test_driver(void)
{
    SECTION("driver: buffers and the address space");
    drv = igd_render_driver(&machine, &chip, NULL);
    CHECK(drv->ready() && !strcmp(drv->name, "i915"));
    CHECK(drv->features == (GPU_FEATURE_SYNCOBJ | GPU_FEATURE_PRIME));
    CHECK(drv->max_file_bytes == RAM / 2);
    CHECK(drv->open(NULL, &priv) == 0);
    uint64_t cap = 7;
    CHECK(drv->get_cap(priv, 999, &cap) == -C3_EINVAL);

    uint32_t a, b, none;
    CHECK(create(0, &none) == -C3_EINVAL);
    CHECK(create(RAM / 2 + 1, &none) == -C3_EINVAL);
    CHECK(create(5000, &a) == 0 && a == 1);
    CHECK(create(4096, &b) == 0 && b == 2);
    struct gpu_bo *bo = handles[a - 1], *other = handles[b - 1];
    CHECK(bo->size == 8192 && bo->map_size == 8192);
    CHECK(((const unsigned char *)page_of(bo, 4096))[0] == 0);

    struct drm_i915_gem_mmap_offset m = { .handle = a, .flags = I915_MMAP_OFFSET_WB };
    CHECK(bo->cache == GPU_CACHE_UNSET);                                    /* GEM_CREATE does not choose */
    CHECK(drv->ioctl(NULL, priv, I915_NR_GEM_MMAP_OFFSET, &m, NULL) == 0 && m.offset == (uint64_t)a << 32);
    CHECK(bo->cache == GPU_CACHE_WB);
    m.flags = I915_MMAP_OFFSET_WC;                                          /* the kind is chosen once */
    CHECK(drv->ioctl(NULL, priv, I915_NR_GEM_MMAP_OFFSET, &m, NULL) == -C3_EINVAL);
    m.handle = b;
    CHECK(drv->ioctl(NULL, priv, I915_NR_GEM_MMAP_OFFSET, &m, NULL) == 0 && other->cache == GPU_CACHE_WC);
    m.handle = a;
    m.flags = I915_MMAP_OFFSET_UC;
    CHECK(drv->ioctl(NULL, priv, I915_NR_GEM_MMAP_OFFSET, &m, NULL) == -C3_EINVAL);
    m.flags = 0;                                                            /* GTT: there is no aperture */
    CHECK(drv->ioctl(NULL, priv, I915_NR_GEM_MMAP_OFFSET, &m, NULL) == -C3_EINVAL);
    m.flags = I915_MMAP_OFFSET_WB; m.handle = 7;
    CHECK(drv->ioctl(NULL, priv, I915_NR_GEM_MMAP_OFFSET, &m, NULL) == -C3_ENOENT);
    CHECK(drv->ioctl(NULL, priv, 0x40, &m, NULL) == -C3_ENOTTY);

    uint64_t root = igd_render_root(priv), high = 0xffff800000000000ull;
    CHECK(igd_render_bind(priv, bo, 0x10000) == 0);
    CHECK(walk(root, 0x11000) == ppgtt_pte(m_phys(NULL, page_of(bo, 4096)), PPGTT_WB));
    CHECK(igd_render_bind(priv, bo, 0x10000) == 0);
    CHECK(igd_render_bind(priv, other, 0x11000) == -C3_EBUSY);
    CHECK(igd_render_bind(priv, bo, 0x11000) == 0);                         /* moves onto itself */
    CHECK(walk(root, 0x12000) == ppgtt_pte(m_phys(NULL, page_of(bo, 4096)), PPGTT_WB));
    CHECK(walk(root, 0x10000) == walk(root, 0));
    CHECK(igd_render_bind(priv, other, high) == 0 && walk(root, high & (PPGTT_LIMIT - 1)) != walk(root, 0));
    CHECK(igd_render_bind(priv, other, 1ull << 50) == -C3_EINVAL);          /* not canonical */

    gem_close(a);
    CHECK(walk(root, 0x11000) == walk(root, 0));                            /* the last reference unbinds */
    gem_close(b);
    CHECK(walk(root, high & (PPGTT_LIMIT - 1)) == walk(root, 0));
    drv->close(priv);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);

    SECTION("driver: a buffer that outlives a file which bound it");
    void *first = NULL, *second = NULL;
    CHECK(drv->open(NULL, &first) == 0 && drv->open(NULL, &second) == 0);
    priv = first;
    CHECK(create(4096, &a) == 0);
    bo = gpu_bo_get(NULL, a);                                               /* as a mapping or an import does */
    CHECK(igd_render_bind(first, bo, 0x10000) == 0);
    CHECK(igd_render_bind(second, bo, 0x20000) == 0);                       /* one place in each file */
    uint64_t pte = ppgtt_pte(m_phys(NULL, page_of(bo, 0)), PPGTT_WB);
    CHECK(walk(igd_render_root(first), 0x10000) == pte && walk(igd_render_root(second), 0x20000) == pte);
    gem_close(a);
    drv->close(first);
    CHECK(walk(igd_render_root(second), 0x20000) == pte);
    gpu_bo_put(bo);                                                         /* bo_free() after that close() */
    CHECK(walk(igd_render_root(second), 0x20000) == walk(igd_render_root(second), 0));
    drv->close(second);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);

    SECTION("driver: no memory while making or binding a buffer");
    CHECK(drv->open(NULL, &priv) == 0);
    int pages = live_pages, allocs = live_allocs;
    for (int k = 0; k < 5; k++) {
        uint32_t h;
        fail_after = k;
        CHECK(create(3 * RENDER_PAGE, &h) == -C3_ENOMEM);
        fail_after = -1;
        CHECK(live_pages == pages && live_allocs == allocs);
    }
    CHECK(create(4096, &a) == 0);
    pages = live_pages, allocs = live_allocs;
    for (int k = 0; k < 7; k++) {
        fail_after = k;
        CHECK(igd_render_bind(priv, handles[a - 1], 0x10000) == -C3_ENOMEM);
        fail_after = -1;
        CHECK(live_pages == pages && live_allocs == allocs);
    }
    gem_close(a);
    drv->close(priv);
    CHECK(live_pages == 0 && live_allocs == 0);
}

static long get_param(int32_t id, int *value)
{
    struct drm_i915_getparam g = { .param = id, .value = (uintptr_t)value };
    return drv->ioctl(NULL, priv, I915_NR_GETPARAM, &g, NULL);
}

/* One item, the way Mesa asks: its length (or -errno), and the answer in 'data' when 'length' is not 0 */
static int ask(uint64_t id, void *data, int32_t length)
{
    struct drm_i915_query_item item = { .query_id = id, .length = length, .data_ptr = (uintptr_t)data };
    struct drm_i915_query q = { .num_items = 1, .items_ptr = (uintptr_t)&item };
    CHECK(drv->ioctl(NULL, priv, I915_NR_QUERY, &q, NULL) == 0);
    return item.length;
}

static void test_queries(void)
{
    SECTION("what the chip is");
    drv = igd_render_driver(&machine, &chip, NULL);
    CHECK(drv->open(NULL, &priv) == 0);
    int v = -1;
    CHECK(get_param(I915_PARAM_CHIPSET_ID, &v) == 0 && v == 0x4c8b);
    CHECK(get_param(I915_PARAM_REVISION, &v) == 0 && v == 4);
    CHECK(get_param(I915_PARAM_CS_TIMESTAMP_FREQUENCY, &v) == 0 && v == 19200000);
    /* without any of these ANV does not list the device */
    static const int needed[] = { I915_PARAM_HAS_EXECBUF2, I915_PARAM_HAS_WAIT_TIMEOUT, I915_PARAM_HAS_EXEC_SOFTPIN,
        I915_PARAM_HAS_EXEC_ASYNC, I915_PARAM_HAS_EXEC_CAPTURE, I915_PARAM_HAS_EXEC_FENCE_ARRAY,
        I915_PARAM_HAS_EXEC_TIMELINE_FENCES, I915_PARAM_HAS_CONTEXT_ISOLATION, I915_PARAM_MMAP_GTT_VERSION };
    for (unsigned i = 0; i < sizeof(needed) / sizeof(needed[0]); i++)
        CHECK(get_param(needed[i], &v) == 0 && v > 0);
    CHECK(get_param(I915_PARAM_PXP_STATUS, &v) == -C3_ENODEV);
    CHECK(get_param(I915_PARAM_HUC_STATUS, &v) == -C3_ENODEV);
    CHECK(get_param(9999, &v) == -C3_EINVAL);
    CHECK(get_param(I915_PARAM_CHIPSET_ID, NULL) == -C3_EFAULT);

    union { uint8_t b[256]; uint64_t align; } u;
    int n = ask(DRM_I915_QUERY_TOPOLOGY_INFO, NULL, 0);
    CHECK(n == 16 + 14);
    memset(u.b, 0xaa, sizeof(u.b));
    CHECK(ask(DRM_I915_QUERY_TOPOLOGY_INFO, u.b, n) == n && u.b[n] == 0xaa);
    const struct drm_i915_query_topology_info *t = (const void *)u.b;
    const uint8_t *mask = u.b + sizeof(*t);
    CHECK(t->max_slices == 1 && t->max_subslices == 6 && t->max_eus_per_subslice == 16);
    CHECK(mask[0] == 1 && mask[t->subslice_offset] == 0x3);
    for (int s = 0; s < 6; s++) {
        const uint8_t *eu = mask + t->eu_offset + s * t->eu_stride;
        CHECK(s < 2 ? eu[0] == 0xff && eu[1] == 0x0f : !eu[0] && !eu[1]);
    }
    CHECK(ask(DRM_I915_QUERY_TOPOLOGY_INFO, u.b, n - 1) == -C3_EINVAL);

    n = ask(DRM_I915_QUERY_ENGINE_INFO, NULL, 0);
    CHECK(n == 16 + 2 * 56 && ask(DRM_I915_QUERY_ENGINE_INFO, u.b, n) == n);
    const struct drm_i915_engine_info *e = (const void *)(u.b + 16);
    CHECK(u.b[0] == 2 && e[0].engine_class == I915_ENGINE_CLASS_RENDER && e[1].engine_class == I915_ENGINE_CLASS_COPY);

    n = ask(DRM_I915_QUERY_MEMORY_REGIONS, NULL, 0);
    CHECK(n == 16 + 88 && ask(DRM_I915_QUERY_MEMORY_REGIONS, u.b, n) == n);
    const struct drm_i915_memory_region_info *m = (const void *)(u.b + 16);
    CHECK(u.b[0] == 1 && m->memory_class == I915_MEMORY_CLASS_SYSTEM && m->probed_size == RAM &&
          m->unallocated_size == RAM);

    CHECK(ask(DRM_I915_QUERY_HWCONFIG_BLOB, NULL, 0) == -C3_ENODEV);
    CHECK(ask(99, NULL, 0) == -C3_EINVAL);
    struct drm_i915_query q = { .num_items = 17 };
    CHECK(drv->ioctl(NULL, priv, I915_NR_QUERY, &q, NULL) == -C3_EINVAL);
    q.num_items = 1;                                                        /* items nowhere */
    CHECK(drv->ioctl(NULL, priv, I915_NR_QUERY, &q, NULL) == -C3_EFAULT);
    drv->close(priv);

    SECTION("a platform that has not read the fuses or the clock");
    static const struct igd_gpu_info little = { .device_id = 0x4c8b };
    drv = igd_render_driver(&machine, &little, NULL);
    CHECK(drv->open(NULL, &priv) == 0);
    CHECK(get_param(I915_PARAM_CS_TIMESTAMP_FREQUENCY, &v) == -C3_ENODEV);
    CHECK(ask(DRM_I915_QUERY_TOPOLOGY_INFO, NULL, 0) == -C3_ENODEV);
    drv->close(priv);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);
}

/* The figures from the registers read on the real chip, and what a program then gets */
static void test_chip_figures(void)
{
    SECTION("the chip's figures from its registers");
    const struct igd_chip_regs real = { .eu_disable = 0x88, .slice_enable = 1, .dss_enable = 3, .ctc_mode = 4,
                                        .rpm_config0 = 0x80000004, .timestamp_override = 0x14017 };
    struct igd_gpu_info i = { .device_id = 0x4c8b };
    CHECK(igd_chip_from_regs(&i, &real));
    CHECK(i.subslices == 0x3 && i.eus == 0x3f3f && i.cs_timestamp_hz == 12000000);

    struct igd_chip_regs r = real;
    r.ctc_mode = 1;                                                         /* from the override register */
    CHECK(igd_chip_from_regs(&i, &r) && i.cs_timestamp_hz == 24200000);
    r = real;
    r.rpm_config0 = 1 << 3 | 3 << 1;                                        /* 19.2 MHz, undivided by one */
    CHECK(igd_chip_from_regs(&i, &r) && i.cs_timestamp_hz == 19200000);
    r.rpm_config0 = 4 << 3;                                                 /* no such crystal */
    CHECK(!igd_chip_from_regs(&i, &r) && i.cs_timestamp_hz == 19200000);    /* and nothing changed */

    static const struct igd_chip_regs asleep = { 0 };
    CHECK(!igd_chip_from_regs(&i, &asleep));
    r = real; r.eu_disable = ~0u;    CHECK(!igd_chip_from_regs(&i, &r));
    r = real; r.eu_disable = 0xff;   CHECK(!igd_chip_from_regs(&i, &r));
    r = real; r.slice_enable = 3;    CHECK(!igd_chip_from_regs(&i, &r));
    r = real; r.dss_enable = 0;      CHECK(!igd_chip_from_regs(&i, &r));
    r = real; r.dss_enable = ~0u;    CHECK(!igd_chip_from_regs(&i, &r));
    r = real; r.ctc_mode = 1; r.timestamp_override = 0; CHECK(!igd_chip_from_regs(&i, &r));

    struct igd_gpu_info other = { .device_id = 0x4c8a };
    CHECK(!igd_chip_from_table(&other) && !other.subslices && !other.cs_timestamp_hz);

    static struct igd_gpu_info table = { .device_id = 0x4c8b, .revision = 4 };
    CHECK(igd_chip_from_table(&table));
    drv = igd_render_driver(&machine, &table, NULL);
    CHECK(drv->open(NULL, &priv) == 0);
    int v = -1;
    CHECK(get_param(I915_PARAM_CS_TIMESTAMP_FREQUENCY, &v) == 0 && v == 12000000);
    union { uint8_t b[64]; uint64_t align; } u;
    int n = ask(DRM_I915_QUERY_TOPOLOGY_INFO, NULL, 0);
    CHECK(n == 16 + 14 && ask(DRM_I915_QUERY_TOPOLOGY_INFO, u.b, n) == n);
    const uint8_t *mask = u.b + sizeof(struct drm_i915_query_topology_info);
    CHECK(mask[1] == 0x3 && mask[2] == 0x3f && mask[3] == 0x3f && mask[4] == 0x3f && mask[5] == 0x3f && !mask[6]);
    drv->close(priv);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);
}

static long call(unsigned nr, void *arg) { return drv->ioctl(NULL, priv, nr, arg, NULL); }

static long context_param(unsigned nr, uint32_t id, uint64_t param, uint64_t *value)
{
    struct drm_i915_gem_context_param c = { .ctx_id = id, .param = param, .value = *value };
    long r = call(nr, &c);
    *value = c.value;
    return r;
}

/* Contexts as Mesa makes them: an engine map and "not recoverable" in a chain of extensions */
struct engine_map { uint64_t extensions; struct i915_engine_class_instance e[IGD_CONTEXT_ENGINES + 1]; };

static long create_context(struct engine_map *map, uint32_t n, uint32_t *id)
{
    struct drm_i915_gem_context_create_ext_setparam recoverable = {
        .param = { .param = I915_CONTEXT_PARAM_RECOVERABLE },
    };
    struct drm_i915_gem_context_create_ext_setparam engines = {
        .base = { .next_extension = (uintptr_t)&recoverable },
        .param = { .param = I915_CONTEXT_PARAM_ENGINES, .value = (uintptr_t)map, .size = 8 + 4 * n },
    };
    struct drm_i915_gem_context_create_ext c = {
        .flags = I915_CONTEXT_CREATE_FLAGS_USE_EXTENSIONS, .extensions = (uintptr_t)&engines,
    };
    long r = call(I915_NR_GEM_CONTEXT_CREATE, &c);
    *id = c.ctx_id;
    return r;
}

static void test_contexts(void)
{
    SECTION("contexts");
    drv = igd_render_driver(&machine, &chip, NULL);
    CHECK(drv->open(NULL, &priv) == 0);
    uint64_t v = 0;
    CHECK(context_param(I915_NR_GEM_CONTEXT_GETPARAM, 0, I915_CONTEXT_PARAM_GTT_SIZE, &v) == 0 && v == PPGTT_LIMIT);
    CHECK(context_param(I915_NR_GEM_CONTEXT_GETPARAM, 0, I915_CONTEXT_PARAM_VM, &v) == -C3_EINVAL);
    CHECK(context_param(I915_NR_GEM_CONTEXT_GETPARAM, 1, I915_CONTEXT_PARAM_GTT_SIZE, &v) == -C3_ENOENT);
    CHECK(context_param(I915_NR_GEM_CONTEXT_GETPARAM, ~0u, I915_CONTEXT_PARAM_GTT_SIZE, &v) == -C3_ENOENT);
    v = 512;
    CHECK(context_param(I915_NR_GEM_CONTEXT_SETPARAM, 0, I915_CONTEXT_PARAM_PRIORITY, &v) == -C3_ENODEV);

    static struct engine_map map = { .e = { { I915_ENGINE_CLASS_RENDER, 0 }, { I915_ENGINE_CLASS_COPY, 0 } } };
    uint32_t id;
    CHECK(create_context(&map, 2, &id) == 0 && id == 1);
    v = 1;
    CHECK(context_param(I915_NR_GEM_CONTEXT_GETPARAM, 1, I915_CONTEXT_PARAM_RECOVERABLE, &v) == 0 && v == 0);
    v = 1;
    CHECK(context_param(I915_NR_GEM_CONTEXT_SETPARAM, 1, I915_CONTEXT_PARAM_RECOVERABLE, &v) == 0);
    v = 0;
    CHECK(context_param(I915_NR_GEM_CONTEXT_GETPARAM, 1, I915_CONTEXT_PARAM_RECOVERABLE, &v) == 0 && v == 1);
    CHECK(context_param(I915_NR_GEM_CONTEXT_SETPARAM, 1, I915_CONTEXT_PARAM_ENGINES, &v) == -C3_EINVAL);
    CHECK(context_param(I915_NR_GEM_CONTEXT_SETPARAM, 1, I915_CONTEXT_PARAM_VM, &v) == -C3_EINVAL);
    CHECK(context_param(I915_NR_GEM_CONTEXT_SETPARAM, 2, I915_CONTEXT_PARAM_RECOVERABLE, &v) == -C3_ENOENT);

    /* engines that are not there, and maps that are not maps: nothing is made */
    CHECK(create_context(&map, 0, &id) == -C3_EINVAL);
    CHECK(create_context(&map, IGD_CONTEXT_ENGINES + 1, &id) == -C3_EINVAL);
    map.e[1].engine_instance = 1;
    CHECK(create_context(&map, 2, &id) == -C3_ENOENT);
    map.e[1] = (struct i915_engine_class_instance){ 2, 0 };                 /* video */
    CHECK(create_context(&map, 2, &id) == -C3_ENOENT);
    map.e[1].engine_class = I915_ENGINE_CLASS_COPY;
    map.extensions = 1;
    CHECK(create_context(&map, 2, &id) == -C3_EINVAL);
    map.extensions = 0;

    struct drm_i915_gem_context_create_ext_setparam loop = { .param = { .param = I915_CONTEXT_PARAM_RECOVERABLE } };
    loop.base.next_extension = (uintptr_t)&loop;
    struct drm_i915_gem_context_create_ext c = {
        .flags = I915_CONTEXT_CREATE_FLAGS_USE_EXTENSIONS, .extensions = (uintptr_t)&loop,
    };
    CHECK(call(I915_NR_GEM_CONTEXT_CREATE, &c) == -C3_E2BIG);
    loop.base.next_extension = 0, loop.base.name = 7;
    CHECK(call(I915_NR_GEM_CONTEXT_CREATE, &c) == -C3_EINVAL);
    loop.base.name = 0, loop.param.ctx_id = 1;
    CHECK(call(I915_NR_GEM_CONTEXT_CREATE, &c) == -C3_EINVAL);
    c.flags = 4;
    CHECK(call(I915_NR_GEM_CONTEXT_CREATE, &c) == -C3_EINVAL);

    /* the short form; every id is used once and comes back when its context is destroyed */
    struct drm_i915_gem_context_create_ext plain = { 0 };
    for (uint32_t i = 2; i <= IGD_CONTEXTS; i++)
        CHECK(call(I915_NR_GEM_CONTEXT_CREATE, &plain) == 0 && plain.ctx_id == i);
    CHECK(call(I915_NR_GEM_CONTEXT_CREATE, &plain) == -C3_ENOMEM);
    struct drm_i915_gem_context_destroy d = { .ctx_id = 5 };
    CHECK(call(I915_NR_GEM_CONTEXT_DESTROY, &d) == 0);
    CHECK(call(I915_NR_GEM_CONTEXT_DESTROY, &d) == -C3_ENOENT);
    CHECK(call(I915_NR_GEM_CONTEXT_CREATE, &plain) == 0 && plain.ctx_id == 5);
    d.ctx_id = 0;
    CHECK(call(I915_NR_GEM_CONTEXT_DESTROY, &d) == -C3_ENOENT);
    d.ctx_id = 1, d.pad = 1;
    CHECK(call(I915_NR_GEM_CONTEXT_DESTROY, &d) == -C3_EINVAL);

    drv->close(priv);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);
}

/* One execbuffer2 as Mesa builds it: the batch last, every buffer pinned */
static struct drm_i915_gem_exec_object2 obj[4];
static struct drm_i915_gem_execbuffer2 eb;

static void eb_start(uint32_t n)
{
    memset(obj, 0, sizeof(obj));
    for (uint32_t i = 0; i < n; i++)
        obj[i] = (struct drm_i915_gem_exec_object2){ .handle = i + 1, .offset = 0x100000ull * (i + 1),
            .flags = EXEC_OBJECT_PINNED | EXEC_OBJECT_SUPPORTS_48B_ADDRESS };
    eb = (struct drm_i915_gem_execbuffer2){ .buffers_ptr = (uintptr_t)obj, .buffer_count = n,
        .flags = I915_EXEC_NO_RELOC | I915_EXEC_HANDLE_LUT };
}

static long run(void)
{
    calls[0] = 0;
    return call(I915_NR_GEM_EXECBUFFER2, &eb);
}

static void test_execbuffer(void)
{
    SECTION("execbuffer: what is refused before anything happens");
    drv = igd_render_driver(&machine, &chip, &mock_engine);
    CHECK(drv->open(NULL, &priv) == 0);
    uint32_t h[3];
    for (int i = 0; i < 3; i++) CHECK(create(4096, &h[i]) == 0 && h[i] == (uint32_t)i + 1);

    eb_start(2);
    CHECK(run() == 0);
    static const uint64_t bad_flags[] = { 1ull << 16, 1ull << 17, 1ull << 20, 1ull << 40, 2, 4 };
    for (unsigned i = 0; i < sizeof(bad_flags) / sizeof(bad_flags[0]); i++) {
        eb_start(2);
        eb.flags |= bad_flags[i];
        CHECK(run() == -C3_EINVAL && !calls[0]);
    }
    eb_start(2); eb.buffer_count = 0;               CHECK(run() == -C3_EINVAL);
    eb_start(2); eb.buffer_count = 1025;            CHECK(run() == -C3_EINVAL);
    eb_start(2); eb.DR4 = 1;                        CHECK(run() == -C3_EINVAL);
    eb_start(2); eb.rsvd2 = 1;                      CHECK(run() == -C3_EINVAL);
    eb_start(2); eb.rsvd1 = 7;                      CHECK(run() == -C3_ENOENT);
    eb_start(2); eb.buffers_ptr = 0;                CHECK(run() == -C3_EFAULT);
    eb_start(2); obj[0].handle = 9;                 CHECK(run() == -C3_ENOENT);
    eb_start(2); obj[0].handle = 2;                 CHECK(run() == -C3_EINVAL);
    eb_start(2); obj[0].flags &= ~EXEC_OBJECT_PINNED; CHECK(run() == -C3_EINVAL);
    eb_start(2); obj[0].flags |= 1u << 1;           CHECK(run() == -C3_EINVAL);
    eb_start(2); obj[0].relocation_count = 1;       CHECK(run() == -C3_EINVAL);
    eb_start(2); obj[0].alignment = 3;              CHECK(run() == -C3_EINVAL);
    eb_start(2); obj[0].offset = 0x100800;          CHECK(run() == -C3_EINVAL);
    eb_start(2); obj[0].offset = obj[1].offset;     CHECK(run() == -C3_EINVAL);    /* two at one address */
    eb_start(2); obj[0].offset = 1ull << 32;        CHECK(run() == 0);
    obj[0].flags = EXEC_OBJECT_PINNED;              CHECK(run() == -C3_EINVAL);    /* needs 48 bits */
    eb_start(2); eb.batch_start_offset = 4;         CHECK(run() == -C3_EINVAL);
    eb_start(2); eb.batch_start_offset = 4096;      CHECK(run() == -C3_EINVAL);
    eb_start(2); eb.batch_len = 4104;               CHECK(run() == -C3_EINVAL);
    eb_start(2); obj[1].flags |= EXEC_OBJECT_WRITE; CHECK(run() == -C3_EINVAL);
    eb_start(2); eb.num_cliprects = 1;              CHECK(run() == -C3_EINVAL);
    eb_start(2); eb.cliprects_ptr = 8;              CHECK(run() == -C3_EINVAL);
    CHECK(!calls[0] && !locked);

    SECTION("execbuffer: binding, buffer use and the order of the fence calls");
    eb_start(3);
    obj[0].flags |= EXEC_OBJECT_WRITE;
    obj[1].flags |= EXEC_OBJECT_ASYNC;
    eb.batch_start_offset = 64;
    struct drm_i915_gem_exec_fence f[3] = { { 4, I915_EXEC_FENCE_SIGNAL }, { 5, I915_EXEC_FENCE_WAIT },
                                            { 6, I915_EXEC_FENCE_WAIT | I915_EXEC_FENCE_SIGNAL } };
    eb.flags |= I915_EXEC_FENCE_ARRAY;
    eb.num_cliprects = 3;
    eb.cliprects_ptr = (uintptr_t)f;
    CHECK(run() == 0 && !strcmp(calls, "nw5.0 w6.0 hs4.0 s6.0 qPE"));
    CHECK(the_fence.nheld == 3 && held[2] == 3 && !the_fence.signals);        /* the engine's to signal */
    CHECK(held_flags[0] == GPU_HOLD_WRITE && held_flags[1] == GPU_HOLD_ASYNC && !held_flags[2]);
    CHECK(job.batch == 0x300000 + 64 && job.engine_class == I915_ENGINE_CLASS_RENDER && job.context == 0);
    CHECK(job.pml4 == igd_render_root(priv) && job.file == priv);
    for (int i = 0; i < 3; i++) CHECK(handles[i]->refs == 1);
    CHECK(walk(job.pml4, 0x200000) == ppgtt_pte(m_phys(NULL, page_of(handles[1], 0)), PPGTT_WB));
    eb.flags |= I915_EXEC_BATCH_FIRST;
    obj[0].flags &= ~(uint64_t)EXEC_OBJECT_WRITE;
    CHECK(run() == 0 && job.batch == 0x100000 + 64);
    eb.flags |= I915_EXEC_USE_EXTENSIONS;
    CHECK(run() == -C3_EINVAL);
    f[0].flags = 4; eb.flags &= ~(uint64_t)I915_EXEC_USE_EXTENSIONS;
    CHECK(run() == -C3_EINVAL);
    eb.num_cliprects = 257;                         CHECK(run() == -C3_EINVAL);

    uint64_t points[2] = { 7, 9 };
    struct drm_i915_gem_exec_fence tl[2] = { { 4, I915_EXEC_FENCE_WAIT }, { 5, I915_EXEC_FENCE_SIGNAL } };
    struct drm_i915_gem_execbuffer_ext_timeline_fences ext = {
        .fence_count = 2, .handles_ptr = (uintptr_t)tl, .values_ptr = (uintptr_t)points,
    };
    eb_start(2);
    eb.flags |= I915_EXEC_USE_EXTENSIONS;
    eb.cliprects_ptr = (uintptr_t)&ext;
    CHECK(run() == 0 && !strcmp(calls, "nw4.7 hs5.9 qPE"));
    ext.base.name = 1;                              CHECK(run() == -C3_EINVAL);
    ext.base.name = 0, ext.base.next_extension = (uintptr_t)&ext;
    CHECK(run() == -C3_EINVAL);
    ext.base.next_extension = 0, ext.values_ptr = 0;
    CHECK(run() == 0 && !strcmp(calls, "nw4.0 hs5.0 qPE"));

    SECTION("execbuffer: a submission that fails never counts as done");
    eb_start(2);
    engine_error = -C3_EIO;                     /* queued: EXECBUFFER2 has succeeded, the fence tells */
    CHECK(run() == 0 && !strcmp(calls, "nhqPES") && !the_fence.ok);
    admitted = 1;                               /* waited for: the program hears it, and nothing is published */
    CHECK(run() == -C3_EIO && !strcmp(calls, "nhWEpS") && !the_fence.ok);
    admitted = 0;
    engine_error = 0;
    admitted = -C3_EPERM;                       /* refused before it is queued */
    CHECK(run() == -C3_EPERM && !strcmp(calls, "nhpS") && !the_fence.ok);
    admitted = 0;
    hold_error = -C3_ENOMEM;
    CHECK(run() == -C3_ENOMEM && !strcmp(calls, "nhpS") && !the_fence.ok);
    hold_error = 0;
    no_fence = 1;
    CHECK(run() == -C3_ENOMEM && !strcmp(calls, "n"));
    no_fence = 0;
    tl[0].handle = 99;
    eb.flags |= I915_EXEC_USE_EXTENSIONS;
    eb.cliprects_ptr = (uintptr_t)&ext;
    CHECK(run() == -C3_ENOENT && !strcmp(calls, "nw99.0 pS"));

    SECTION("execbuffer: engines of a context, and addresses used again");
    static struct engine_map map = { .e = { { I915_ENGINE_CLASS_COPY, 0 } } };
    uint32_t id;
    CHECK(create_context(&map, 1, &id) == 0);
    CHECK(finished > 0);                            /* every job the engine took was waited for */
    eb_start(2); eb.rsvd1 = id;
    CHECK(run() == 0 && job.engine_class == I915_ENGINE_CLASS_COPY && job.context == id);
    eb.flags |= 1;                                  CHECK(run() == -C3_EINVAL);
    eb_start(2); eb.flags |= I915_EXEC_BLT;
    CHECK(run() == 0 && job.engine_class == I915_ENGINE_CLASS_COPY);

    eb_start(2);
    CHECK(run() == 0);
    struct drm_i915_gem_exec_object2 first = obj[0];
    obj[0].handle = 3;                              /* another buffer where buffer 1 was */
    engine_busy = 1;
    CHECK(run() == -C3_EBUSY);
    engine_busy = 0;
    queue_busy = 1, drained = 0;                    /* jobs still queued: waited for, not refused */
    CHECK(run() == 0 && drained == 1);
    obj[0] = first;
    CHECK(run() == 0);
    obj[0].handle = 3;
    CHECK(run() == 0 && walk(job.pml4, 0x100000) == ppgtt_pte(m_phys(NULL, page_of(handles[2], 0)), PPGTT_WB));
    obj[0] = first, obj[0].offset = 0x900000;       /* a buffer that moves */
    CHECK(run() == 0);
    obj[0].offset = 0xa00000;
    engine_busy = 1;
    CHECK(run() == -C3_EBUSY);
    engine_busy = 0;
    CHECK(run() == 0 && walk(job.pml4, 0x900000) == walk(job.pml4, 0));
    SECTION("execbuffer: what the engine hears of contexts");
    resets_seen = 2;
    struct drm_i915_reset_stats stats = { .ctx_id = id };
    CHECK(call(I915_NR_GET_RESET_STATS, &stats) == 0 && stats.batch_active == 2 && !stats.batch_pending);
    resets_seen = 0, release_count = 0;
    struct drm_i915_gem_context_destroy gone = { .ctx_id = id };
    CHECK(call(I915_NR_GEM_CONTEXT_DESTROY, &gone) == 0 && release_count == 1 && released == id &&
          released_file == priv);
    CHECK(call(I915_NR_GEM_CONTEXT_DESTROY, &gone) == -C3_ENOENT && release_count == 1);
    for (int i = 0; i < 3; i++) gem_close(h[i]);
    const void *file = priv;
    drv->close(priv);
    CHECK(release_count == 2 && released == IGD_ALL_CONTEXTS && released_file == file);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);

    SECTION("execbuffer: no engine, so nothing runs and no fence is made");
    drv = igd_render_driver(&machine, &chip, NULL);
    CHECK(drv->open(NULL, &priv) == 0);
    CHECK(create(4096, &h[0]) == 0 && create(4096, &h[1]) == 0);
    eb_start(2);
    CHECK(run() == -C3_ENODEV && !calls[0]);
    eb_start(2); obj[0].handle = 9;                 CHECK(run() == -C3_ENOENT);
    gem_close(h[0]); gem_close(h[1]);
    drv->close(priv);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);
}

static void test_composer_flag(void)
{
    SECTION("the composer's flag: asked for each submission, and only there and for the timestamp");
    drv = igd_render_driver(&machine, &chip, &mock_engine);
    CHECK(drv->open(NULL, &priv) == 0);
    struct drm_i915_gem_create c = { .size = RENDER_PAGE };
    composer_asked = 0;
    CHECK(call(I915_NR_GEM_CREATE, &c) == 0 && !composer_asked);
    eb_start(1);
    for (int i = 0; i < 2; i++) {
        composer_file = !i;                     /* the second time the role is gone: nothing was kept */
        CHECK(call(I915_NR_GEM_EXECBUFFER2, &eb) == 0 && job.composer == !i);
    }
    CHECK(composer_asked == 2);
    struct drm_i915_reg_read r = { .offset = I915_REG_READ_TIMESTAMP };
    CHECK(call(I915_NR_REG_READ, &r) == -C3_ENODEV && composer_asked == 3);
    composer_file = false;
    gem_close((uint32_t)c.handle);
    drv->close(priv);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);
}

static struct igd_submit_times told[2];
static int told_count[2];
static uint64_t m_time_us(void *ctx) { return clock_us; }
static void m_times(void *ctx, bool composer, const struct igd_submit_times *t)
{
    CHECK(!locked);
    told[composer] = *t;
    told_count[composer]++;
}
static int m_from_user_slow(struct proc *p, void *dst, uint64_t at, size_t n)
{
    clock_us += cost_copy;
    return m_from_user(p, dst, at, n);
}

static void test_times(void)
{
    SECTION("where the time of the submissions goes: every step apart, the composer apart");
    static struct igd_mem timed;                /* the driver keeps the pointer */
    timed = machine;
    timed.time_us = m_time_us;
    timed.times = m_times;
    timed.from_user = m_from_user_slow;
    drv = igd_render_driver(&timed, &chip, &mock_engine);
    CHECK(drv->open(NULL, &priv) == 0);
    uint32_t h;
    CHECK(create(4096, &h) == 0);
    clock_us = 1000;
    cost_copy = 10, cost_deps = 30, cost_submit = 400, cost_run = 1000000;
    eb_start(1);
    for (int i = 0; i < 4; i++) CHECK(run() == 0);
    CHECK(!told_count[0]);                      /* not yet 5 seconds */
    engine_error = -C3_EIO, admitted = 1;
    CHECK(run() == -C3_EIO);                    /* never ran: not counted */
    engine_error = 0, admitted = 0;
    composer_file = true;
    CHECK(run() == 0);
    composer_file = false;
    CHECK(!told_count[0] && !told_count[1]);
    CHECK(run() == 0);
    CHECK(told_count[0] == 1 && !told_count[1]);
    CHECK(told[0].jobs == 5 && told[0].prepare_us == 50 && told[0].place_us == 0 && told[0].deps_us == 150);
    CHECK(told[0].queue_us == 2000 && told[0].run_us == 5000000 && told[0].longest_us == 1000440);
    for (int i = 0; i < 4; i++) CHECK(run() == 0);
    CHECK(told_count[0] == 1);                  /* the sums began again */
    cost_run = 2;
    CHECK(run() == 0 && told_count[0] == 1);
    clock_us += 5000000;
    composer_file = true;
    CHECK(run() == 0 && told_count[1] == 1 && told[1].jobs == 2 && told[1].run_us == 1000002);
    composer_file = false;
    cost_copy = cost_deps = cost_submit = cost_run = 0;
    gem_close(h);
    drv->close(priv);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);
}

/* The first runs on a PC: the program's batch is replaced by the kernel's */
static void test_fixed_batch(void)
{
    SECTION("a fixed batch: in every address space, and it runs in place of the program's");
    static const uint32_t words[] = { 0x10000002u, 0x200000u, 0, 0x5e2005e2u, 0x05000000u };
    const uint64_t at = 0x400000000000ull;
    drv = igd_render_driver(&machine, &chip, &mock_engine);
    igd_render_fixed_batch(words, 5, at);
    CHECK(drv->open(NULL, &priv) == 0);
    uint64_t pte = walk(igd_render_root(priv), at);
    CHECK(pte && !memcmp(pool[((pte & ~0xfffull) - PHYS(0)) / RENDER_PAGE], words, sizeof(words)));
    uint32_t h[2];
    CHECK(create(4096, &h[0]) == 0 && create(4096, &h[1]) == 0);
    eb_start(2);
    CHECK(run() == 0 && job.batch == at);
    CHECK(walk(job.pml4, 0x200000));                /* the program's buffers are bound as usual */
    eb_start(2); eb.batch_start_offset = 4;         CHECK(run() == -C3_EINVAL);     /* and still checked */
    eb_start(2); obj[0].offset = at;                CHECK(run() == -C3_EBUSY);      /* its page is taken */
    gem_close(h[0]); gem_close(h[1]);
    drv->close(priv);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);

    igd_render_fixed_batch(NULL, 0, 0);
    CHECK(drv->open(NULL, &priv) == 0 && igd_render_batch(priv, 0x1000) == 0x1000);
    drv->close(priv);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);
}

/* GEM_CREATE_EXT the way Mesa calls it, and the reset statistics */
static void test_create_ext(void)
{
    SECTION("buffers with extensions; reset statistics");
    drv = igd_render_driver(&machine, &chip, NULL);
    CHECK(drv->open(NULL, &priv) == 0);
    struct drm_i915_gem_memory_class_instance ram = { I915_MEMORY_CLASS_SYSTEM, 0 };
    struct drm_i915_gem_create_ext_memory_regions regions = {
        .base = { .name = I915_GEM_CREATE_EXT_MEMORY_REGIONS }, .num_regions = 1, .regions = (uintptr_t)&ram,
    };
    struct drm_i915_gem_create_ext c = { .size = 5000, .extensions = (uintptr_t)&regions };
    CHECK(call(I915_NR_GEM_CREATE_EXT, &c) == 0 && c.handle == 1 && c.size == 8192);
    c.flags = 1;                                    CHECK(call(I915_NR_GEM_CREATE_EXT, &c) == -C3_EINVAL);
    c.flags = 0;
    ram.memory_class = 1;                           CHECK(call(I915_NR_GEM_CREATE_EXT, &c) == -C3_EINVAL);
    ram.memory_class = 0, regions.num_regions = 2;  CHECK(call(I915_NR_GEM_CREATE_EXT, &c) == -C3_EINVAL);
    regions.num_regions = 1, regions.base.next_extension = (uintptr_t)&regions;
    CHECK(call(I915_NR_GEM_CREATE_EXT, &c) == -C3_EINVAL);
    regions.base.next_extension = 0, regions.base.name = I915_GEM_CREATE_EXT_SET_PAT;
    CHECK(call(I915_NR_GEM_CREATE_EXT, &c) == -C3_ENODEV);
    regions.base.name = I915_GEM_CREATE_EXT_PROTECTED_CONTENT;
    CHECK(call(I915_NR_GEM_CREATE_EXT, &c) == -C3_ENODEV);
    c.extensions = 0;
    CHECK(call(I915_NR_GEM_CREATE_EXT, &c) == 0 && c.handle == 2);
    gem_close(1); gem_close(2);

    struct drm_i915_reset_stats s = { .reset_count = 5, .batch_active = 5, .batch_pending = 5 };
    CHECK(call(I915_NR_GET_RESET_STATS, &s) == 0 && !s.reset_count && !s.batch_active && !s.batch_pending);
    s.ctx_id = 3;                                   CHECK(call(I915_NR_GET_RESET_STATS, &s) == -C3_ENOENT);
    s.ctx_id = 0, s.flags = 1;                      CHECK(call(I915_NR_GET_RESET_STATS, &s) == -C3_EINVAL);
    drv->close(priv);
    CHECK(live_pages == 0 && live_allocs == 0 && !locked);
}

static void test_lrc(void)
{
    SECTION("context image, descriptor and ring commands");
    static uint32_t s[LRC_STATE_WORDS];
    for (int engine = LRC_RENDER; engine <= LRC_COPY; engine++) {
        uint32_t base = engine == LRC_RENDER ? 0x2000 : 0x22000;
        memset(s, 0, sizeof(s));
        lrc_state_init(s, engine, 0x7000, 16384, 0x123456000ull, false);
        /* each value follows the register i915 says it belongs to (gt/intel_lrc_reg.h) */
        CHECK(s[CTX_CONTEXT_CONTROL - 1] == base + 0x244 && s[CTX_RING_HEAD - 1] == base + 0x34);
        CHECK(s[CTX_RING_TAIL - 1] == base + 0x30 && s[CTX_RING_START - 1] == base + 0x38);
        CHECK(s[CTX_RING_CTL - 1] == base + 0x3c && s[CTX_PDP0_UDW - 1] == base + 0x274);
        CHECK(s[CTX_PDP0_LDW - 1] == base + 0x270);
        CHECK(s[CTX_RING_START] == 0x7000 && s[CTX_RING_CTL] == (12288 | 1) && !s[CTX_RING_TAIL]);
        CHECK(s[CTX_PDP0_UDW] == 1 && s[CTX_PDP0_LDW] == 0x23456000);
        CHECK(s[CTX_CONTEXT_CONTROL] == 0x00090009);
        CHECK(!s[0] && s[1] == (0x11000000u | 25 | 1u << 19 | 1u << 12));     /* 13 registers */
        if (engine == LRC_RENDER) {
            CHECK(s[CTX_R_PWR_CLK_STATE - 1] == base + 0x0c8 && s[CTX_MI_MODE] == base + 0x09c);
            CHECK(s[CTX_MI_MODE + 1] == 0x01000000 && s[185] == 0x05000001);
            CHECK(s[CTX_R_PWR_CLK_STATE] == 0x80041000);        /* one slice, powered */
        }
    }
    /* a copy of a saved image goes on behind what is written here, so nothing ends the batch there */
    for (int engine = LRC_RENDER; engine <= LRC_COPY; engine++) {
        static uint32_t fresh[LRC_STATE_WORDS], saved[LRC_STATE_WORDS];
        memset(fresh, 0, sizeof(fresh));
        for (unsigned i = 0; i < LRC_STATE_WORDS; i++) saved[i] = 0xdead0000u + i;
        lrc_state_init(fresh, engine, 0x7000, 16384, 0x123456000ull, false);
        lrc_state_init(saved, engine, 0x7000, 16384, 0x123456000ull, true);
        unsigned ends = 0;
        for (unsigned i = 0; i < LRC_STATE_WORDS; i++) {
            ends += saved[i] == 0x05000001u;
            if (fresh[i] == 0x05000001u) CHECK(saved[i] == 0xdead0000u + i);
        }
        CHECK(!ends && saved[CTX_CONTEXT_CONTROL] == 0x00090008);
    }
    CHECK(lrc_descriptor(0x45000, 5, LRC_RENDER) == (0x45000ull | 1 | 4 | 0x18 | 0x100 | 5ull << 37));
    CHECK(lrc_descriptor(0x45000, 1, LRC_COPY) >> 61 == 3);

    for (int engine = LRC_RENDER; engine <= LRC_COPY; engine++) {
        uint32_t ring[LRC_REQUEST_WORDS + 1];
        memset(ring, 0xaa, sizeof(ring));
        uint32_t n = lrc_request(ring, engine, 0x1234567890ull, 0x8000, 42, false, NULL, 0, NULL, 0, 0), found = 0;
        CHECK(n <= LRC_REQUEST_WORDS && !(n & 1) && ring[n] == 0xaaaaaaaa);
        for (uint32_t i = 0; i + 2 < n; i++)
            if (ring[i] == (0x31u << 23 | 1 | 1 << 8)) found += ring[i + 1] == 0x34567890 && ring[i + 2] == 0x12;
        CHECK(found == 1);
        uint32_t seqnos = 0, interrupts = 0;
        for (uint32_t i = 0; i < n; i++) seqnos += ring[i] == 42, interrupts += ring[i] == 0x02u << 23;
        CHECK(seqnos == 1 && interrupts == 1);
        /* walked by the lengths in the headers, as the engine does, the commands end where the request ends */
        uint32_t at = 0, flushes = 0;
        while (at < n) {
            uint32_t op = ring[at] >> 23, len = ring[at] >> 29 == 3 || op >= 0x10 ? (ring[at] & 0xff) + 2 : 1;
            CHECK(ring[at] >> 29 == 3 || op == 0 || op == 0x02 || op == 0x05 || op == 0x08 || op == 0x26 || op == 0x31 ||
                  op == 0x1c || op == 0x22 || op == 0x0b || op == 0x1d);      /* flush off; force wake */
            if (ring[at] >> 29 == 0 && op == 0x26) {
                flushes++;
                CHECK(len == 4);                    /* a 64-bit address and one value */
            }
            at += len;
        }
        CHECK(at == n && flushes == (engine == LRC_COPY ? 3 : 0));

        /* the engine's aux table is invalidated before the batch, and waited for */
        uint32_t aux = engine == LRC_COPY ? 0x4248 : 0x4208, batch_at = 0, aux_at = 0, waited = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (ring[i] == (0x31u << 23 | 1 | 1 << 8)) batch_at = i;
            if (ring[i] == aux && ring[i + 1] == 1 && !aux_at) aux_at = i;
            if (ring[i] == (0x1cu << 23 | 3 | 1 << 16 | 1 << 15 | 4 << 12)) waited = ring[i + 2] == aux;
        }
        CHECK(aux_at && aux_at < batch_at && waited);

        /* only a context's first request loads its workarounds */
        uint32_t plain = n;
        n = lrc_request(ring, engine, 0x1234567890ull, 0x8000, 42, true, NULL, 0, NULL, 0, 0);
        const struct igd_reg *r;
        uint32_t count = igd_ctx_regs(engine == LRC_COPY, &r), loads = 0;
        CHECK(n <= LRC_REQUEST_WORDS && !(n & 1) && n > plain && count);
        for (uint32_t i = 0; i < n; i++)
            if (ring[i] == (0x22u << 23 | (2 * count - 1))) loads += ring[i + 1] == r[0].reg;
        CHECK(loads == 1);

        /* a change of client, in the longest request: one load of them all, before the batch, and it fits */
        struct lrc_load load[IGD_CLIENT_REGS];
        for (uint32_t i = 0; i < IGD_CLIENT_REGS; i++) load[i] = (struct lrc_load){ igd_client_regs()[i].reg, 7000 + i };
        uint32_t first = n;
        memset(ring, 0xaa, sizeof(ring));
        n = lrc_request(ring, engine, 0x1234567890ull, 0x8000, 42, true, load, IGD_CLIENT_REGS, NULL, 0, 0);
        CHECK(n <= LRC_REQUEST_WORDS && !(n & 1) && ring[n] == 0xaaaaaaaa && n == first + 2 + 2 * IGD_CLIENT_REGS + (engine == LRC_RENDER ? 6 : 0));
        uint32_t at_load = 0, at_batch = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (ring[i] == (0x22u << 23 | (2 * IGD_CLIENT_REGS - 1))) at_load = i;
            if (ring[i] == (0x31u << 23 | 1 | 1 << 8)) at_batch = i;
        }
        CHECK(at_load && at_load < at_batch);
        for (uint32_t i = 0; i < IGD_CLIENT_REGS; i++)
            CHECK(ring[at_load + 1 + 2 * i] == load[i].reg && ring[at_load + 2 + 2 * i] == 7000 + i);
    }
}

static void test_program_memory(void)
{
    SECTION("GPU memory per program: a quarter of the RAM");
    drv = igd_render_driver(&machine, &chip, NULL);
    CHECK(drv->open(NULL, &priv) == 0);
    uint32_t a, none;
    caller = 1;
    int before = live_allocs;
    CHECK(create(RAM / 4 + 4096, &none) == -C3_ENOMEM && live_allocs == before);
    for (int i = 0; i < 100; i++) {                 /* what is given back counts no more */
        CHECK(create(1 << 20, &a) == 0);
        gem_close(a);
    }
    caller = 0;
    drv->close(priv);
}

/* Every table of the tree at 'table' and every page its leaf entries lead to. 'unused': what an unused entry of each
 * level leads to, the scratch page and the scratch tables. */
static void collect(uint64_t table, int level, const uint64_t *unused, uint64_t *tables, int *nt, uint64_t *leaves,
                    int *nl)
{
    uint64_t *t = pool[(table - PHYS(0)) / RENDER_PAGE];
    tables[(*nt)++] = table;
    for (int i = 0; i < 512; i++) {
        uint64_t at = t[i] & 0x0000fffffffff000ull;
        if (!(t[i] & PPGTT_PRESENT) || at == unused[level]) continue;
        if (level) collect(at, level - 1, unused, tables, nt, leaves, nl);
        else leaves[(*nl)++] = at;
    }
}

/* Down the last address, which nothing is bound to */
static void unused_of(uint64_t root, uint64_t *unused)
{
    uint64_t at = root;
    for (int l = 3; l >= 0; l--) {
        uint64_t *t = pool[(at - PHYS(0)) / RENDER_PAGE];
        unused[l] = at = t[511] & 0x0000fffffffff000ull;
    }
}

/* Runs last: a lost GPU keeps its pages */
static void test_lost(void)
{
    SECTION("no page table is mapped in a GPU address space");
    const struct gpu_driver *drv = igd_render_driver(&machine, &chip, &mock_engine);
    void *first = NULL, *second = NULL;
    CHECK(drv->open(NULL, &first) == 0 && drv->open(NULL, &second) == 0);
    struct drm_i915_gem_create c = { .size = 3 * RENDER_PAGE };
    CHECK(drv->ioctl(NULL, first, I915_NR_GEM_CREATE, &c, NULL) == 0);
    struct gpu_bo *bo = gpu_bo_get(NULL, c.handle);
    CHECK(bo && igd_render_bind(first, bo, 0x40000000ull - RENDER_PAGE) == 0);
    struct { void *priv; uint64_t va; } at[2] = { { first, 0x40000000ull - RENDER_PAGE }, { second, 0x200000 } };
    CHECK(igd_render_bind(second, bo, at[1].va) == 0);
    for (int f = 0; f < 2; f++) {
        static uint64_t tables[64], leaves[64];
        int nt = 0, nl = 0;
        uint64_t root = igd_render_root(at[f].priv);
        uint64_t unused[4];
        unused_of(root, unused);
        collect(root, 3, unused, tables, &nt, leaves, &nl);
        CHECK(nl == 3 && nt >= 4);
        /* the scratch page is mapped too, everywhere else; its tables are tables only */
        for (int l = 1; l < 4; l++) CHECK(unused[0] != unused[l]);
        for (int i = 0; i < nl; i++)
            for (int k = 0; k < nt; k++) CHECK(leaves[i] != tables[k]);
    }

    SECTION("a lost GPU: nothing new, and no page is given back");
    gpu_lost = true;
    int pages = live_pages;
    uint32_t held = igd_render_pages();
    CHECK(held == (uint32_t)pages);
    void *third = NULL;
    CHECK(drv->open(NULL, &third) == -C3_EIO && !third);
    struct drm_i915_gem_create more = { .size = RENDER_PAGE };
    CHECK(drv->ioctl(NULL, first, I915_NR_GEM_CREATE, &more, NULL) == -C3_EIO);
    struct drm_i915_gem_execbuffer2 eb = { .buffer_count = 1 };
    CHECK(drv->ioctl(NULL, first, I915_NR_GEM_EXECBUFFER2, &eb, NULL) == -C3_EIO);
    CHECK(live_pages == pages);
    gpu_bo_put(bo);
    gem_close(c.handle);
    drv->close(first);                              /* the programs have gone */
    drv->close(second);
    CHECK(live_pages == pages && igd_render_pages() == held && !locked && !live_allocs);
    gpu_lost = false;
    for (int i = 0; i < POOL; i++)
        if (pool[i]) free(pool[i]), pool[i] = NULL;
    live_pages = 0;
}

int main(void)
{
    test_entries();
    test_tables();
    test_ranges();
    test_driver();
    test_queries();
    test_chip_figures();
    test_contexts();
    test_execbuffer();
    test_composer_flag();
    test_times();
    test_fixed_batch();
    test_create_ext();
    test_program_memory();
    test_lrc();
    CHECK(pages_freed_while_cached == 0);
    test_lost();
    return test_end("render");
}
