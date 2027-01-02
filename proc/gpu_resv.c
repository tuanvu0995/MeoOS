/* The buffers of a submission and the fences on them (docs/graphics/gpu-device.md, "Buffer fences"): gpu_fence_hold(),
 * implicit synchronisation between files and programs that share a buffer, and the sync files in and out of a
 * buffer's descriptor.
 *
 * A buffer keeps the fences that have not signalled of the submissions using it, each marked as a write or a
 * read. A reader waits for the writes, a writer for all of them. Nothing is replaced, only what has signalled is
 * taken out: a write that did not wait (GPU_HOLD_ASYNC) or gave up waiting must not hide the ones before it.
 *
 * No submission can come to wait for itself: a fence's dependencies are all fixed before it can be reached
 * through a buffer, a syncobj or a sync file (gpu_fence.sealed).
 *
 * The lists are guarded by the core's lock. An entry has a reference on its fence; a fence has one on its
 * buffers until the clean-up task gives them back, after it has signalled. */
#include "gpu_core.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"

#define BO_FENCES_MAX       64          /* fences not yet signalled on one buffer */

struct gpu_bo_fence {
    struct gpu_bo_fence *next;
    struct gpu_fence *fence;
    bool write;
};

/* ---- the list of one buffer (all with the core's lock held) ---- */

/* Take out what has signalled ('all': everything); the number left */
static uint32_t prune(struct gpu_bo *bo, bool all)
{
    uint32_t left = 0;
    for (struct gpu_bo_fence **link = &bo->fences; *link; ) {
        struct gpu_bo_fence *e = *link;
        if (!all && !e->fence->signalled) {
            left++;
            link = &e->next;
            continue;
        }
        *link = e->next;
        gpu_fence_unref(e->fence);
        kfree(e);
    }
    return left;
}

static struct gpu_bo_fence *find(struct gpu_bo *bo, const struct gpu_fence *fence)
{
    struct gpu_bo_fence *e = bo->fences;
    while (e && e->fence != fence) e = e->next;
    return e;
}

/* Put 'fence' on the buffer, with an entry taken from *spare unless it is there already */
static void record(struct gpu_bo *bo, struct gpu_fence *fence, bool write, struct gpu_bo_fence **spare)
{
    struct gpu_bo_fence *e = find(bo, fence);
    if (e) {
        e->write |= write;
        return;
    }
    e = *spare;
    *spare = e->next;
    gpu_fence_ref(fence);
    *e = (struct gpu_bo_fence){ .next = bo->fences, .fence = fence, .write = write };
    bo->fences = e;
}

static void spare_free(struct gpu_bo_fence *spare)
{
    while (spare) {
        struct gpu_bo_fence *next = spare->next;
        kfree(spare);
        spare = next;
    }
}

/* 'n' entries for record(), made ahead so that nothing can fail half way; false: none were made */
static bool spare_new(uint32_t n, struct gpu_bo_fence **spare)
{
    *spare = NULL;
    while (n--) {
        struct gpu_bo_fence *e = kmalloc_owner(sizeof(*e), OWNER_KERNEL);
        if (!e) {
            spare_free(*spare);
            *spare = NULL;
            return false;
        }
        e->next = *spare;
        *spare = e;
    }
    return true;
}

void gpu_resv_destroy(struct gpu_bo *bo)
{
    gpu_lock();
    prune(bo, true);
    gpu_unlock();
}

/* ---- a submission's buffers ---- */

/* Make x wait for what each buffer's use asks, then put x on the buffers. In one step under the lock, so that two
 * submissions are ordered the same way on every buffer they share. 0, or -ENOMEM with nothing changed. */
static int synchronise(struct gpu_fence *x, struct gpu_bo *const *bo, const uint32_t *flags, uint32_t n,
                       struct gpu_bo_fence **spare)
{
    int r = 0;
    gpu_lock();
    uint32_t before = x->ndeps;
    for (uint32_t i = 0; i < n && !r; i++) {
        if (prune(bo[i], false) >= BO_FENCES_MAX) r = -C3_ENOMEM;
        if (flags[i] & GPU_HOLD_ASYNC) continue;
        for (const struct gpu_bo_fence *e = bo[i]->fences; e && !r; e = e->next)
            if (e->write || (flags[i] & GPU_HOLD_WRITE)) r = gpu_fence_depend(x, e->fence);
    }
    if (r)
        while (x->ndeps > before) gpu_fence_unref(x->deps[--x->ndeps]);
    else
        for (uint32_t i = 0; i < n; i++) record(bo[i], x, flags[i] & GPU_HOLD_WRITE, spare);
    gpu_unlock();
    return r;
}

int gpu_fence_hold(struct gpu_fence *x, const uint32_t *handles, const uint32_t *flags, uint32_t n)
{
    if (x->sealed) return -C3_EINVAL;
    if (!n) return 0;
    if (n > GPU_HANDLES) return -C3_EINVAL;
    for (uint32_t i = 0; flags && i < n; i++)
        if (flags[i] & ~(uint32_t)(GPU_HOLD_WRITE | GPU_HOLD_ASYNC)) return -C3_EINVAL;
    struct gpu_bo **held = kmalloc_owner(n * sizeof(*held), OWNER_KERNEL);
    if (!held) return -C3_ENOMEM;
    uint32_t got = 0;
    int r = 0;
    while (got < n && (held[got] = gpu_bo_get(x->file, handles[got]))) got++;
    if (got < n) r = -C3_EINVAL;
    if (!r && flags) {
        struct gpu_bo_fence *spare;
        r = spare_new(n, &spare) ? synchronise(x, held, flags, n, &spare) : -C3_ENOMEM;
        spare_free(spare);
    }
    if (r) {
        while (got) gpu_bo_put(held[--got]);
        kfree(held);
        return r;
    }
    x->held = held;
    x->nheld = n;
    x->sealed = true;
    return 0;
}

void gpu_resv_release(struct gpu_fence *x)
{
    gpu_lock();
    for (uint32_t i = 0; i < x->nheld; i++) prune(x->held[i], false);
    gpu_unlock();
    for (uint32_t i = 0; i < x->nheld; i++) gpu_bo_put(x->held[i]);
    kfree(x->held);                     /* the device is done with them */
    x->held = NULL;
    x->nheld = 0;
}

/* ---- the descriptor of a buffer ---- */

/* What the caller would have to wait for, each with a reference: to read ('write' false) the writes, to write all */
static uint32_t fences_of(struct gpu_bo *bo, bool write, struct gpu_fence *fences[BO_FENCES_MAX])
{
    uint32_t n = 0;
    gpu_lock();
    prune(bo, false);
    for (const struct gpu_bo_fence *e = bo->fences; e && n < BO_FENCES_MAX; e = e->next)
        if (write || e->write) gpu_fence_ref(fences[n++] = e->fence);
    gpu_unlock();
    return n;
}

/* Before the processor reads or writes the buffer in a mapping: the GPU is done with it. Afterwards there is nothing
 * to do: every mapping has the caching the device can live with (gpu_bo.cache). */
static long cpu_access(struct gpu_bo *bo, uint64_t flags)
{
    if (!(flags & DMA_BUF_SYNC_RW) || (flags & ~(uint64_t)(DMA_BUF_SYNC_RW | DMA_BUF_SYNC_END))) return -C3_EINVAL;
    if (flags & DMA_BUF_SYNC_END) return 0;
    struct gpu_fence *fences[BO_FENCES_MAX + 1];
    uint32_t n = fences_of(bo, flags & DMA_BUF_SYNC_WRITE, fences);
    fences[n] = NULL;
    long r = n ? gpu_sync_wait_all(fences) : 0;
    while (n) gpu_fence_unref(fences[--n]);
    return r;
}

static long export_sync_file(struct gpu_bo *bo, struct proc *p, bool write)
{
    struct gpu_fence *fences[BO_FENCES_MAX];
    uint32_t n = fences_of(bo, write, fences);
    long fd = gpu_sync_file_new(p, fences, n);          /* of none: signalled already */
    while (n) gpu_fence_unref(fences[--n]);
    return fd;
}

/* The fences of a sync file become the buffer's, as writes or reads */
static long import_sync_file(struct gpu_bo *bo, struct proc *p, int fd, bool write)
{
    struct gpu_fence *fences[BO_FENCES_MAX];
    int n = gpu_sync_file_fences(p, fd, fences, BO_FENCES_MAX);
    if (n < 0) return n;
    struct gpu_bo_fence *spare;
    long r = spare_new((uint32_t)n, &spare) ? 0 : -C3_ENOMEM;
    if (!r) {
        gpu_lock();
        uint32_t count = prune(bo, false);
        for (int i = 0; i < n; i++) count += !fences[i]->signalled && !find(bo, fences[i]);
        if (count > BO_FENCES_MAX) r = -C3_ENOMEM;
        for (int i = 0; i < n && !r; i++)
            if (!fences[i]->signalled) record(bo, fences[i], write, &spare);
        gpu_unlock();
    }
    spare_free(spare);
    while (n) gpu_fence_unref(fences[--n]);
    return r;
}

long gpu_resv_ioctl(struct gpu_bo *bo, struct proc *p, unsigned long req, uint64_t uarg)
{
    if ((uint32_t)req == DMA_BUF_IOCTL_SYNC) {
        struct dma_buf_sync s;
        if (copy_from_user(p, &s, uarg, sizeof(s))) return -C3_EFAULT;
        task_nokill_enter();
        long r = cpu_access(bo, s.flags);
        task_nokill_leave();
        return r;
    }
    bool out = (uint32_t)req == DMA_BUF_IOCTL_EXPORT_SYNC_FILE;
    if (!out && (uint32_t)req != DMA_BUF_IOCTL_IMPORT_SYNC_FILE) return -C3_ENOTTY;
    struct dma_buf_sync_file a;
    if (copy_from_user(p, &a, uarg, sizeof(a))) return -C3_EFAULT;
    if (!(a.flags & DMA_BUF_SYNC_RW) || (a.flags & ~(uint32_t)DMA_BUF_SYNC_RW)) return -C3_EINVAL;
    bool write = a.flags & DMA_BUF_SYNC_WRITE;
    task_nokill_enter();
    long r;
    if (!out) {
        r = import_sync_file(bo, p, a.fd, write);
    } else if ((r = export_sync_file(bo, p, write)) >= 0) {
        a.fd = (int32_t)r;
        r = 0;
        if (copy_to_user(p, uarg, &a, sizeof(a))) {
            proc_fd_close(p, a.fd);
            r = -C3_EFAULT;
        }
    }
    task_nokill_leave();
    return r;
}

/* ---- test builds: submissions that signal when the test says, so that buffer fences can be looked at ---- */
#ifdef C3_TESTS
static struct gpu_fence *kept[GPU_TEST_KEPT];       /* GPU_TEST_KEEP: of no file, under the core's lock */

/* Where the fence of 'slot' is remembered, or NULL */
static struct gpu_fence **test_slot(struct gpu_file *f, uint32_t slot)
{
    if (slot < GPU_TEST_FENCES) return &f->test_fence[slot];
    return slot - GPU_TEST_FENCES < GPU_TEST_KEPT ? &kept[slot - GPU_TEST_FENCES] : NULL;
}

long gpu_test_fence(struct gpu_file *f, struct drm_test_fence *a, struct proc *p)
{
    uint32_t handles[GPU_TEST_HELD], flags[GPU_TEST_HELD];
    if (!a->count || a->count > GPU_TEST_HELD) return -C3_EINVAL;
    if (copy_from_user(p, handles, a->handles, a->count * sizeof(*handles)) ||
        copy_from_user(p, flags, a->flags, a->count * sizeof(*flags))) return -C3_EFAULT;
    uint32_t slot = a->mode & GPU_TEST_KEEP ? GPU_TEST_FENCES : 0;
    while (test_slot(f, slot) && *test_slot(f, slot)) slot++;
    if (!test_slot(f, slot) || (!(a->mode & GPU_TEST_KEEP) && slot >= GPU_TEST_FENCES)) return -C3_ENOMEM;
    struct gpu_fence *x = gpu_fence_new(f);
    if (!x) return -C3_ENOMEM;
    long r = gpu_fence_hold(x, handles, flags, a->count);
    if (!r && (r = gpu_fence_fd(x, p)) >= 0) {
        a->fd = (int32_t)r;
        r = 0;
    }
    if (r) {
        gpu_fence_signal(x, false);
        return r;
    }
    a->deps = 0;
    for (uint32_t i = 0; i < x->ndeps; i++) a->deps += !x->deps[i]->signalled;
    a->waited = a->mode & GPU_TEST_WAIT ? (int32_t)gpu_fence_wait_deps(x) : 0;
    *test_slot(f, slot) = x;
    a->slot = slot;
    return 0;
}

long gpu_test_signal(struct gpu_file *f, uint32_t slot)
{
    gpu_lock();
    struct gpu_fence **at = test_slot(f, slot), *x = at ? *at : NULL;
    if (x) *at = NULL;
    gpu_unlock();
    if (!x) return -C3_EINVAL;
    gpu_fence_signal(x, true);
    return 0;
}

void gpu_test_close(struct gpu_file *f)
{
    for (uint32_t i = 0; i < GPU_TEST_FENCES; i++) gpu_test_signal(f, i);
}
#endif
