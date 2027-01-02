/* The GPU core (include/gpu.h; docs/graphics/gpu-device.md): /dev/gpu0, its open files, handles, buffer lifetimes,
 * mmap, fences as sync-file descriptors and clean-up. What a buffer or a command is, the driver says.
 * A submission's buffers and the fences on them are in gpu_resv.c.
 *
 * A file is used by the process that opened it and by no other. Its parts and what keeps them:
 *   buffers  a reference for every handle (of any file), every mapped range, every exported descriptor and every
 *            submission that names it; no file holds a buffer, a file only pays for it
 *   fences   a reference for the submission (dropped by the clean-up task) and one for every descriptor; the
 *            submission's keeps the buffers it names (gpu_fence_hold()) until then
 *   file     the descriptor and every pending submission
 *
 * A buffer's mapped bytes count against one file that has a handle of it, else against the file that last had
 * one. A closed file that still pays for a buffer (mapped, or passed on as a descriptor) gives up its slot and
 * lingers, out of everybody's way, until the buffer is gone; one process may leave GPU_LINGER of those.
 * Sync files and syncobjs are in gpu_sync.c; what both files share is in gpu_core.h.
 *
 * close() of the file and the end of a range only hand work to the task "gpu": neither may wait for the device.
 *
 * Locking: 'lock' guards the handle tables and the counts of the files. The lists to the task, the reference
 * counts of buffers and fences are changed with interrupts masked, since a mapping drops its reference with the
 * process's memory lock held and a fence signals from an interrupt. */
#include "gpu_core.h"
#include "composer.h"
#include "devfile.h"
#include "fdops.h"
#include "gpu_abi.h"
#include "kmod.h"
#include "c3os_syscall.h"
#include "pci.h"

#define GPU_FILES           32              /* open files, system-wide */
#define GPU_FILES_EACH      16              /* of one process: it cannot take them all */
#define GPU_MAP_DEFAULT     (192u << 20)    /* bytes of mappable buffers per file, unless the driver says */
#define GPU_PENDING         8               /* submissions per file not yet signalled */
#define GPU_LINGER          8               /* closed files of one process that still pay for buffers */
#define GPU_ARG_MAX         128             /* bytes of an ioctl's argument */
#define DRAIN_US            5000000u        /* a closed file's submissions are waited for this long */

#define L_MAP_SHARED        0x01u
#define L_MAP_TYPE          0x03u
#define L_PROT_READ         1u
#define L_PROT_WRITE        2u
#define L_PROT_EXEC         4u

static const struct fdops gpu_ops;

static struct {
    const struct gpu_driver *driver;
    struct gpu_file *file[GPU_FILES];       /* allocated at open, freed by the task */
    struct rmutex lock;
    sem_t work;
    bool task;
    struct gpu_bo *dead_bos;
    struct gpu_fence *dead_fences;
    struct gpu_fence *open_fences;          /* not signalled: at most GPU_FILES * GPU_PENDING */
    struct gpu_file *lingering;
    volatile bool lost;                     /* the driver faulted: it is not called any more */
} g = { .lock = RMUTEX_INIT };

void gpu_lock(void) { task_nokill_enter(); rmutex_lock(&g.lock); }
void gpu_unlock(void) { rmutex_unlock(&g.lock); task_nokill_leave(); }

/* ---- who pays for a buffer (all with the core's lock held) ---- */

static void charge(struct gpu_file *f, struct gpu_bo *bo)
{
    bo->payer = f;
    bo->charged_next = f->charged;
    bo->charged_link = &f->charged;
    if (f->charged) f->charged->charged_link = &bo->charged_next;
    f->charged = bo;
    f->mapped += bo->map_size;
}

static void uncharge(struct gpu_bo *bo)
{
    struct gpu_file *f = bo->payer;
    if (!f) return;
    *bo->charged_link = bo->charged_next;
    if (bo->charged_next) bo->charged_next->charged_link = bo->charged_link;
    bo->payer = NULL;
    f->mapped -= bo->map_size;
    if (!f->lingering || f->charged) return;
    struct gpu_file **link = &g.lingering;          /* it paid for its last buffer: it goes */
    while (*link != f) link = &(*link)->lingering_next;
    *link = f->lingering_next;
    kfree(f);
}

static bool holds(const struct gpu_file *f, const struct gpu_bo *bo)
{
    for (uint32_t i = 0; i < f->handles; i++)
        if (f->handle[i] == bo) return true;
    return false;
}

static void handle_set(struct gpu_file *f, uint32_t i, struct gpu_bo *bo)
{
    f->handle[i] = bo;
    if (i >= f->handles) f->handles = i + 1;
}

/* f gave up its handle of bo: an open file that has one pays from now on, over its limit if need be */
static void pass_on(struct gpu_file *f, struct gpu_bo *bo)
{
    if (bo->payer != f || !bo->shared) return;
    for (int i = 0; i < GPU_FILES; i++) {
        struct gpu_file *other = g.file[i];
        if (!other || other == f || other->closed || !holds(other, bo)) continue;
        uncharge(bo);
        charge(other, bo);
        return;
    }
}

/* ---- buffers ---- */

/* Before a buffer's first write combining or uncached mapping, and before such pages are freed: cached lines of
 * the kernel's own mapping (from zeroing the pages, or read ahead) must not overwrite what was written past them */
static void bo_flush(struct gpu_bo *bo)
{
    if (bo->cache != GPU_CACHE_WC && bo->cache != GPU_CACHE_UC) return;
    for (uint64_t off = 0; off < bo->map_size; off += PAGE_SIZE) {
        enum gpu_cache cache;
        mm_flush_dcache(g.driver->bo_page(bo, off, &cache));
    }
}

/* Of a lost driver the buffer is only forgotten: its pages may still be written by the GPU, and stay taken */
static void bo_destroy(struct gpu_bo *bo)
{
    if (!g.lost) bo_flush(bo);
    gpu_lock();
    uncharge(bo);
    gpu_unlock();
    gpu_resv_destroy(bo);
    if (!g.lost) g.driver->bo_free(bo);
}

void gpu_bo_ref(struct gpu_bo *bo)
{
    irq_state_t s = arch_irq_save();
    bo->refs++;
    arch_irq_restore(s);
}

/* Drop a reference; true: it was the last */
static bool bo_unref(struct gpu_bo *bo)
{
    irq_state_t s = arch_irq_save();
    bool last = !--bo->refs;
    arch_irq_restore(s);
    return last;
}

void gpu_bo_put(struct gpu_bo *bo)
{
    if (bo_unref(bo)) bo_destroy(bo);
}

void gpu_bo_put_later(struct gpu_bo *bo)
{
    if (!bo_unref(bo)) return;
    irq_state_t s = arch_irq_save();
    bo->next = g.dead_bos;
    g.dead_bos = bo;
    arch_irq_restore(s);
    sem_post(&g.work);
}

int gpu_bo_add(struct gpu_file *f, struct gpu_bo *bo)
{
    int r = -C3_ENOMEM;
    bo->cache = GPU_CACHE_WB;
    bo->fences = NULL;
    if (bo->map_size) g.driver->bo_page(bo, 0, &bo->cache);
#ifdef C3_TESTS
    if (f->features & GPU_FEATURE_TEST_CACHE) bo->cache = GPU_CACHE_UNSET;
#endif
    bo->cache_open = bo->cache == GPU_CACHE_UNSET;
    bo_flush(bo);                           /* not published yet: no mapping can come first */
    gpu_lock();
    if (bo->map_size <= f->mapped_max && f->mapped <= f->mapped_max - bo->map_size)
        for (uint32_t i = 0; i < GPU_HANDLES && r < 0; i++) {
            if (f->handle[i]) continue;
            bo->refs = 1;
            bo->shared = false;
            handle_set(f, i, bo);
            charge(f, bo);
            r = (int)i + 1;
        }
    gpu_unlock();
    return r;
}

long gpu_bo_set_cache(struct gpu_bo *bo, enum gpu_cache cache)
{
    if (cache >= GPU_CACHE_UNSET) return -C3_EINVAL;
    gpu_lock();                             /* whoever maps waits here for the flush */
    if (bo->cache == GPU_CACHE_UNSET) {
        bo->cache = cache;
        bo_flush(bo);
    }
    long r = bo->cache == cache ? 0 : -C3_EINVAL;
    gpu_unlock();
    return r;
}

/* The type a mapping uses: write back for a buffer nobody has chosen for, from now on */
static enum gpu_cache bo_cache(struct gpu_bo *bo)
{
    gpu_lock();
    if (bo->cache == GPU_CACHE_UNSET) bo->cache = GPU_CACHE_WB;
    enum gpu_cache cache = bo->cache;
    gpu_unlock();
    return cache;
}

struct gpu_bo *gpu_bo_get(struct gpu_file *f, uint32_t handle)
{
    struct gpu_bo *bo = NULL;
    gpu_lock();
    if (handle && handle <= GPU_HANDLES && (bo = f->handle[handle - 1])) {
        irq_state_t s = arch_irq_save();
        bo->refs++;
        arch_irq_restore(s);
    }
    gpu_unlock();
    return bo;
}

static long gem_close(struct gpu_file *f, uint32_t handle)
{
    struct gpu_bo *bo = NULL;
    gpu_lock();
    if (handle && handle <= GPU_HANDLES) {
        bo = f->handle[handle - 1];
        f->handle[handle - 1] = NULL;
        while (f->handles && !f->handle[f->handles - 1]) f->handles--;
        if (bo) pass_on(f, bo);
    }
    gpu_unlock();
    if (!bo) return -C3_EINVAL;
    if (g.driver->bo_close && !g.lost) g.driver->bo_close(f->priv, bo);
    gpu_bo_put(bo);
    return 0;
}

/* ---- mappings ---- */

static const int cache_prot[] = { [GPU_CACHE_WB] = 0, [GPU_CACHE_WC] = MM_WC, [GPU_CACHE_UC] = MM_UC };

static void map_ref(void *obj)
{
    struct gpu_bo *bo = obj;
    irq_state_t s = arch_irq_save();
    bo->refs++;
    arch_irq_restore(s);
}
static void map_unref(void *obj) { gpu_bo_put_later(obj); }
/* No .page: a buffer is mapped whole at mmap(), and its pages stay the buffer's (include/proc.h) */
static const struct vma_ops map_ops = { .ref = map_ref, .unref = map_unref };

/* Map len bytes of bo from at_bo into p, with mmap()'s arguments. Takes the caller's reference on bo. Every
 * mapping, in every process, caches the pages as the buffer was made. The caller is in a nokill section. */
static long bo_mmap(struct gpu_bo *bo, struct proc *p, const uint64_t *a, uint64_t len, uint64_t at_bo)
{
    uint64_t prot = a[2], flags = a[3];
    long r = g.lost ? -C3_EIO : -C3_EINVAL;
    if (!g.lost && at_bo < bo->map_size && len <= bo->map_size - at_bo) {
        int mm = prot & (L_PROT_READ | L_PROT_WRITE) ? MM_R | (prot & L_PROT_WRITE ? MM_W : 0) : 0;
        uint32_t pages = (uint32_t)(len / PAGE_SIZE);
        mm |= cache_prot[bo_cache(bo)];     /* mprotect() of the range keeps it (proc/umem.c) */
        bool locked = proc_mm_lock(p);
        long at = p->mem->mem_max && p->mem->mm.pages + pages > p->mem->mem_max ? -C3_ENOMEM : proc_mmap_place(p, a[0], len, flags);
        r = at;
        if (at >= 0 && !vma_add_object(p, (uint64_t)at, (uint64_t)at + len, mm, &map_ops, bo, at_bo)) r = -C3_ENOMEM;
        else if (at >= 0) {
            struct gpu_bo *mapped = bo;
            bo = NULL;                      /* the range has the reference */
            for (uint64_t o = 0; o < len; o += PAGE_SIZE) {
                enum gpu_cache cache = GPU_CACHE_WB;
                void *page = g.driver->bo_page(mapped, at_bo + o, &cache);
                long bad = !mapped->cache_open && cache != mapped->cache ? -C3_EINVAL : 0;
                if (!bad && mm_map(&p->mem->mm, (uint64_t)at + o, page, mm | MM_KEEP | MM_SHARED)) bad = -C3_ENOMEM;
                if (bad) {
                    vma_remove(p, (uint64_t)at, (uint64_t)at + len);
                    r = bad;
                    break;
                }
            }
        }
        proc_mm_unlock(p, locked);
    }
    if (bo) gpu_bo_put(bo);
    return r;
}

static long check_mmap(const uint64_t *a, uint64_t at_bo)
{
    if ((a[3] & L_MAP_TYPE) != L_MAP_SHARED || (at_bo & (PAGE_SIZE - 1))) return -C3_EINVAL;
    return a[2] & L_PROT_EXEC ? -C3_EACCES : 0;
}

/* The offset of DRM_IOCTL_VIRTGPU_MAP (and its like) is handle << 32 */
static long gpu_mmap(void *obj, struct proc *p, const uint64_t *a, uint64_t len)
{
    struct gpu_file *f = obj;
    uint64_t off = a[5], at_bo = off & 0xffffffffu;
    if (p->no_gpu) return -C3_EACCES;       /* a file passed to itself before C3_drop_gpu */
    if (p != f->owner || p->pid != f->pid) return -C3_EPERM;
    long r = check_mmap(a, at_bo);
    if (r) return r;
    task_nokill_enter();                    /* the reference is nobody's until the range has it */
    struct gpu_bo *bo = gpu_bo_get(f, (uint32_t)(off >> 32));
    r = bo ? bo_mmap(bo, p, a, len, at_bo) : -C3_EINVAL;
    task_nokill_leave();
    return r;
}

/* ---- buffers as descriptors (PRIME) ---- */

struct dmabuf {
    uint32_t refs;
    struct gpu_bo *bo;                      /* one reference of it */
    bool writable;                          /* exported with DRM_RDWR */
};

static bool dmabuf_ref(void *obj)
{
    struct dmabuf *d = obj;
    irq_state_t s = arch_irq_save();
    d->refs++;
    arch_irq_restore(s);
    return true;
}

static void dmabuf_unref(void *obj)
{
    struct dmabuf *d = obj;
    irq_state_t s = arch_irq_save();
    bool last = !--d->refs;
    arch_irq_restore(s);
    if (!last) return;
    gpu_bo_put_later(d->bo);
    kfree(d);
}

/* The offset is one into the buffer. Any program that has the descriptor may map it. */
static long dmabuf_mmap(void *obj, struct proc *p, const uint64_t *a, uint64_t len)
{
    struct dmabuf *d = obj;
    if (p->no_gpu) return -C3_EACCES;       /* a descriptor received later is no way back */
    long r = check_mmap(a, a[5]);
    if (r) return r;
    if ((a[2] & L_PROT_WRITE) && !d->writable) return -C3_EACCES;
    task_nokill_enter();
    struct gpu_bo *bo = d->bo;
    irq_state_t s = arch_irq_save();
    bo->refs++;
    arch_irq_restore(s);
    r = bo_mmap(bo, p, a, len, a[5]);
    task_nokill_leave();
    return r;
}

static long dmabuf_ioctl(void *obj, unsigned long req, uint64_t arg, struct proc *p)
{
    return gpu_resv_ioctl(((struct dmabuf *)obj)->bo, p, req, arg);
}

/* As Linux: the buffer's size is asked with SEEK_END and offset 0, and SEEK_SET with 0 goes back. Nothing else:
 * a descriptor of a buffer has no position. Mesa learns the size of a buffer it imports this way. */
static long dmabuf_lseek(void *obj, int64_t off, int whence)
{
    if (off || (whence != 0 && whence != 2)) return -C3_EINVAL;
    return whence == 2 ? (long)((struct dmabuf *)obj)->bo->size : 0;
}

static const struct fdops dmabuf_ops = { .close = dmabuf_unref, .ref = dmabuf_ref, .mmap = dmabuf_mmap,
                                         .ioctl = dmabuf_ioctl, .lseek = dmabuf_lseek };

/* A descriptor of the process for the buffer. It takes the caller's reference, also when it fails. */
static int dmabuf_fd(struct gpu_bo *bo, struct proc *p, uint32_t flags)
{
    struct dmabuf *d = kmalloc_owner(sizeof(*d), OWNER_KERNEL);
    if (!d) {
        gpu_bo_put(bo);
        return -C3_ENOMEM;
    }
    *d = (struct dmabuf){ .refs = 1, .bo = bo, .writable = flags & DRM_RDWR };
    gpu_lock();
    bo->shared = true;
    gpu_unlock();
    int fd = proc_fd_install(p, &dmabuf_ops, d);
    if (fd < 0) dmabuf_unref(d);
    else if (flags & DRM_CLOEXEC) proc_slot(p, fd)->flags |= PFD_CLOEXEC;
    return fd;
}

static long handle_to_fd(struct gpu_file *f, struct proc *p, struct drm_prime_handle *a)
{
    if (a->flags & ~(uint32_t)(DRM_CLOEXEC | DRM_RDWR)) return -C3_EINVAL;
    struct gpu_bo *bo = gpu_bo_get(f, a->handle);
    if (!bo) return -C3_ENOENT;
    int fd = dmabuf_fd(bo, p, a->flags);
    if (fd < 0) return fd;
    a->fd = fd;
    return 0;
}

struct gpu_bo *gpu_bo_of_fd(struct proc *p, int fd)
{
    struct dmabuf *d = gpu_fd_object(p, fd, &dmabuf_ops);
    if (!d) return NULL;
    struct gpu_bo *bo = d->bo;
    gpu_bo_ref(bo);
    dmabuf_unref(d);
    return bo;
}

int gpu_bo_fd(struct gpu_bo *bo, struct proc *p)
{
    gpu_bo_ref(bo);
    return dmabuf_fd(bo, p, DRM_CLOEXEC);
}

/* The same buffer imported again, or into the file that made it, gives the handle it has there already */
static long fd_to_handle(struct gpu_file *f, struct proc *p, struct drm_prime_handle *a)
{
    struct dmabuf *d = gpu_fd_object(p, a->fd, &dmabuf_ops);
    if (!d) return -C3_EINVAL;
    int found = -1, unused = -1;
    bool imported = false;
    long r = 0;
    gpu_lock();
    for (uint32_t i = 0; i < f->handles && found < 0; i++) {
        if (f->handle[i] == d->bo) found = (int)i;
        else if (!f->handle[i] && unused < 0) unused = (int)i;
    }
    if (unused < 0 && f->handles < GPU_HANDLES) unused = (int)f->handles;
    if (found < 0 && unused >= 0) {
        /* The file pays where nobody with a handle does: it needs the room then */
        struct gpu_bo *bo = d->bo;
        bool paid = bo->payer && !bo->payer->lingering && holds(bo->payer, bo);
        if (paid || (bo->map_size <= f->mapped_max && f->mapped <= f->mapped_max - bo->map_size)) {
            irq_state_t s = arch_irq_save();
            bo->refs++;
            arch_irq_restore(s);
            handle_set(f, (uint32_t)(found = unused), bo);
            imported = true;
            if (!paid) {
                uncharge(bo);
                charge(f, bo);
            }
        }
    }
    gpu_unlock();
    if (imported && g.driver->bo_import && !g.lost) r = g.driver->bo_import(f->priv, d->bo);
    if (r) gem_close(f, (uint32_t)found + 1);
    dmabuf_unref(d);
    if (r) return r;
    if (found < 0) return -C3_ENOMEM;
    a->handle = (uint32_t)found + 1;
    return 0;
}

/* ---- fences ---- */

void gpu_fence_ref(struct gpu_fence *x)
{
    irq_state_t s = arch_irq_save();
    x->refs++;
    arch_irq_restore(s);
}

void gpu_fence_unref(struct gpu_fence *x)
{
    irq_state_t s = arch_irq_save();
    bool last = !--x->refs;
    arch_irq_restore(s);
    if (last) kfree(x);
}

void *gpu_fd_object(struct proc *p, int fd, const struct fdops *ops)
{
    void *obj = NULL;
    irq_state_t s = arch_irq_save();
    if (proc_fd_used(p, fd) && proc_slot(p, fd)->ops == ops) {
        obj = proc_slot(p, fd)->obj;
        ops->ref(obj);
    }
    arch_irq_restore(s);
    return obj;
}

struct gpu_fence *gpu_fence_new(struct gpu_file *f)
{
    while (!sem_wait_timeout(&f->permits, 100))
        if (task_kill_pending() || g.lost) return NULL;
    struct gpu_fence *x = kmalloc_owner(sizeof(*x), OWNER_KERNEL);
    if (!x) {
        sem_post(&f->permits);
        return NULL;
    }
    *x = (struct gpu_fence){ .file = f, .refs = 1 };
    gpu_lock();
    f->fences++;
    gpu_unlock();
    irq_state_t s = arch_irq_save();
    bool lost = g.lost;
    if (!lost) {
        __sync_add_and_fetch(&f->pending, 1);
        x->next = g.open_fences;
        x->link = &g.open_fences;
        if (x->next) x->next->link = &x->next;
        g.open_fences = x;
    }
    arch_irq_restore(s);
    if (!lost) return x;
    gpu_lock();
    f->fences--;
    gpu_unlock();
    sem_post(&f->permits);
    kfree(x);
    return NULL;
}

void gpu_fence_signal(struct gpu_fence *x, bool ok)
{
    struct gpu_file *f = x->file;
    irq_state_t s = arch_irq_save();
    if (x->signalled) {                     /* gpu_module_lost() was first */
        arch_irq_restore(s);
        return;
    }
    *x->link = x->next;
    if (x->next) x->next->link = x->link;
    x->ok = ok;
    x->signalled = true;
    x->next = g.dead_fences;                /* the task drops the submission's reference */
    g.dead_fences = x;
    __sync_sub_and_fetch(&f->pending, 1);
    sem_post(&f->permits);
    arch_irq_restore(s);
    gpu_sync_signalled();
    sem_post(&g.work);
}

/* ---- the driver is lost ---- */

/* In the trap handler, so that nothing runs between the fault and this. The fences do not go to the clean-up task:
 * the submission's reference stays, and with it the buffers it names and the fence itself, which a task of the
 * driver may still signal. */
void gpu_module_lost(const void *start, size_t size)
{
    if ((uintptr_t)g.driver - (uintptr_t)start >= size) return;
    irq_state_t s = arch_irq_save();
    bool first = !g.lost;
    g.lost = true;
    unsigned n = 0;
    for (struct gpu_fence *x; (x = g.open_fences); n++) {
        g.open_fences = x->next;
        x->next = NULL;
        x->ok = false;
        x->signalled = true;
        __sync_sub_and_fetch(&x->file->pending, 1);
        sem_post(&x->file->permits);
    }
    arch_irq_restore(s);
    if (!first) return;
    gpu_sync_signalled();
    kprintf("[gpu] the driver is lost, the GPU is not used until the next start (%u submissions failed)\n", n);
}

bool gpu_driver_is_lost(void) { return g.lost; }
bool gpu_registered(void) { return g.driver != NULL; }

/* ---- what the driver may use of the kernel's memory ---- */

void *gpu_page_alloc(void) { return page_alloc(1); }

void gpu_page_free(void *page)
{
    if (!g.lost) page_free(page);
}

int gpu_from_user(struct proc *p, void *dst, uint64_t uaddr, size_t n)
{
    return p && current_task->proc == p ? copy_from_user(p, dst, uaddr, n) : -C3_EFAULT;
}

int gpu_to_user(struct proc *p, uint64_t uaddr, const void *src, size_t n)
{
    return p && current_task->proc == p ? copy_to_user(p, uaddr, src, n) : -C3_EFAULT;
}

/* ---- the clean-up task ---- */

/* One closed file, as far as it can go now. True: it is gone. */
static bool retire(struct gpu_file *f)
{
    if (!f->drained) {
        if (f->pending && platform_time_us() - f->closed_us < DRAIN_US) return false;
        if (f->pending) kprintf("[gpu] a closed file still has %u submissions pending\n", (unsigned)f->pending);
        for (uint32_t i = f->handles; i; i--) gem_close(f, i);
        gpu_sync_close_file(f);
        f->drained = true;
    }
    if (!f->shut && !g.lost) {
        gpu_queue_cancel(f);            /* what has not run by now never does */
        g.driver->close(f->priv);
        f->shut = true;
    }
    return !f->pending && !f->fences && !g.lost;    /* a submission that never ends keeps the slot */
}

static void gpu_task(void *arg)
{
    bool waiting = false;                   /* a closed file is not gone yet */
    for (;;) {
        if (waiting) sem_wait_timeout(&g.work, 100);
        else sem_wait(&g.work);
        irq_state_t s = arch_irq_save();
        struct gpu_bo *bo = g.dead_bos;
        struct gpu_fence *x = g.dead_fences;
        g.dead_bos = NULL;
        g.dead_fences = NULL;
        arch_irq_restore(s);
        while (bo) {
            struct gpu_bo *next = bo->next;
            bo_destroy(bo);
            bo = next;
        }
        while (x) {
            struct gpu_fence *next = x->next;
            gpu_resv_release(x);
            gpu_sync_retire_fence(x);
            gpu_lock();
            x->file->fences--;
            gpu_unlock();
            gpu_fence_unref(x);
            x = next;
        }
        waiting = false;
        for (int i = 0; i < GPU_FILES; i++) {
            struct gpu_file *f = g.file[i];
            if (!f || !f->closed) continue;
            if (!retire(f)) { waiting = !g.lost; continue; }    /* a lost driver's files keep their slots */
            gpu_lock();
            g.file[i] = NULL;
            if (f->charged) {                   /* buffers it made live on: the slot does not wait for them */
                f->lingering = true;
                f->lingering_next = g.lingering;
                g.lingering = f;
                f = NULL;
            }
            gpu_unlock();
            kfree(f);
        }
    }
}

/* ---- giving the GPU up (docs/graphics/gpu-device.md, "Giving up the GPU") ---- */

/* Does p still hold a way to the GPU: a descriptor of the device, of a buffer or of a fence, or a mapping? The
 * caller is p's only thread, so what is not there now cannot appear meanwhile. A descriptor of the device counts
 * also where it is another process's file, which p cannot use. What is on its way to p in a socket is no
 * descriptor yet: gpu_ioctl(), gpu_mmap() and dmabuf_mmap() refuse what arrives later. */
static bool gpu_held(struct proc *p)
{
    for (int fd = 0; fd < p->fd_slots; fd++) {
        if (!proc_fd_used(p, fd)) continue;
        const struct fdops *ops = proc_slot(p, fd)->ops;
        if (ops == &dmabuf_ops || gpu_sync_is(ops)) return true;
        const struct fdops *dev;            /* /dev/gpu0 was opened by its path: a file of the VFS */
        void *obj;
        if (proc_devfile(p, fd, &dev, &obj) && dev == &gpu_ops) return true;
    }
    bool held = false, locked = proc_mm_lock(p);
    for (int i = 0; i < p->mem->nvmas && !held; i++) held = p->mem->vmas[i].ops == &map_ops;
    proc_mm_unlock(p, locked);
    return held;
}

static long sys_drop_gpu(struct proc *p, const uint64_t *a)
{
    if (p->no_gpu) return 0;
    if (!proc_wait_alone(p) || gpu_held(p)) return -C3_EBUSY;
    p->no_gpu = true;
    return 0;
}
SYSCALL(C3_drop_gpu, PERM_NONE, sys_drop_gpu);

/* ---- the device file ---- */

static int gpu_open(void *ctx, const struct proc *p, int flags, void **obj)
{
    if (!p) return -C3_EINVAL;              /* programs only */
    if (p->no_gpu) return -C3_EACCES;       /* C3_drop_gpu: system programs too */
    if (g.lost || !g.driver->ready()) return -C3_ENODEV;
    struct gpu_file *f = kmalloc_owner(sizeof(*f), OWNER_KERNEL);
    if (!f) return -C3_ENOMEM;
    memset(f, 0, sizeof(*f));
    f->owner = p;
    f->pid = p->pid;
    sem_init(&f->permits, GPU_PENDING);
    f->features = g.driver->features;
    f->mapped_max = g.driver->max_file_bytes ? g.driver->max_file_bytes : GPU_MAP_DEFAULT;
    int r = g.driver->open(f, &f->priv);
    if (r) { kfree(f); return r; }
    gpu_lock();
    int slot = -1, lingering = 0, own = 0;
    for (const struct gpu_file *old = g.lingering; old; old = old->lingering_next) lingering += old->pid == p->pid;
    for (int i = 0; i < GPU_FILES; i++) own += g.file[i] && g.file[i]->pid == p->pid;
    for (int i = 0; i < GPU_FILES && slot < 0 && lingering < GPU_LINGER && own < GPU_FILES_EACH; i++)
        if (!g.file[i]) g.file[slot = i] = f;
    if (slot >= 0 && !g.task) g.task = task_create("gpu", gpu_task, NULL, 8192, 3, NULL) >= 0;
    bool started = g.task;
    if (slot >= 0 && !started) g.file[slot] = NULL;
    gpu_unlock();
    if (slot < 0 || !started) {
        if (!g.lost) g.driver->close(f->priv);
        kfree(f);
        return slot < 0 ? -C3_EMFILE : -C3_ENOMEM;
    }
    *obj = f;
    return 0;
}

static void gpu_close(void *obj)
{
    struct gpu_file *f = obj;
#ifdef C3_TESTS
    gpu_test_close(f);
#endif
    f->closed_us = platform_time_us();
    smp_mb();
    f->closed = true;
    sem_post(&g.work);
}

static long version(struct drm_version *v, struct proc *p)
{
    uint64_t len = strlen(g.driver->name), room = v->name_len;
    if (room && copy_to_user(p, v->name, g.driver->name, room < len ? room : len)) return -C3_EFAULT;
    v->major = g.driver->major;
    v->minor = v->patchlevel = 0;
    v->name_len = len;
    v->date_len = v->desc_len = 0;
    return 0;
}

/* Where the device is (include/gpu_abi.h) */
_Static_assert(DRM_IOCTL_MEOOS_DEVICE == 0x801064ff, "libdrm's number of it (tools/libdrm/libdrm.c)");
static void where(struct drm_meoos_device *d)
{
    const struct pci_dev *pci = g.driver->pci;
    *d = (struct drm_meoos_device){ .bustype = DRM_MEOOS_BUS_PLATFORM };
    if (!pci) return;
    *d = (struct drm_meoos_device){
        .bustype = DRM_MEOOS_BUS_PCI, .bus = pci->bus, .dev = PCI_DEV(pci), .func = PCI_FN(pci),
        .revision = pci->revision, .vendor = pci->vendor, .device = pci->device,
        .subvendor = pci_cfg_r16(pci, PCI_SUBSYSTEM_VENDOR), .subdevice = pci_cfg_r16(pci, PCI_SUBSYSTEM_ID),
    };
}

/* A call that Linux's primary node answers and its render nodes refuse: drm.h's old ones and being master
 * (up to 0x3f), and the display modes. libdrm's drmIsMaster() goes by the error. */
static bool for_a_display(unsigned nr)
{
    return nr < DRM_NR_DRIVER_FIRST ? nr != DRM_NR_PRIME_HANDLE_TO_FD && nr != DRM_NR_PRIME_FD_TO_HANDLE
                                    : (nr >= 0xa0 && nr <= 0xbe) || (nr >= 0xc6 && nr <= 0xc9) || nr == 0xce || nr == 0xd0;
}

/* The calls every driver has */
static long core_ioctl(struct gpu_file *f, unsigned nr, void *arg, struct proc *p)
{
    switch (nr) {
    case DRM_NR_VERSION:
        return version(arg, p);
    case DRM_NR_GET_CAP: {
        struct drm_get_cap *c = arg;
        if ((f->features & GPU_FEATURE_SYNCOBJ) &&
            (c->capability == DRM_CAP_SYNCOBJ || c->capability == DRM_CAP_SYNCOBJ_TIMELINE)) {
            c->value = 1;
            return 0;
        }
        if ((f->features & GPU_FEATURE_PRIME) && c->capability == DRM_CAP_PRIME) {
            c->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
            return 0;
        }
        if (c->capability == DRM_CAP_TIMESTAMP_MONOTONIC) {
            c->value = 1;
            return 0;
        }
        return g.driver->get_cap(f->priv, c->capability, &c->value);
    }
    case DRM_NR_PRIME_HANDLE_TO_FD:
        return f->features & GPU_FEATURE_PRIME ? handle_to_fd(f, p, arg) : -C3_ENOTTY;
    case DRM_NR_PRIME_FD_TO_HANDLE:
        return f->features & GPU_FEATURE_PRIME ? fd_to_handle(f, p, arg) : -C3_ENOTTY;
    case DRM_NR_GEM_CLOSE:
        return gem_close(f, ((const struct drm_gem_close *)arg)->handle);
    case DRM_NR_MEOOS_DEVICE:
        where(arg);
        return 0;
#ifdef C3_TESTS
    case DRM_NR_TEST_FEATURES:
        f->features = (uint32_t)((const struct drm_test_features *)arg)->features;
        return 0;
    case DRM_NR_TEST_FENCE:
        return gpu_test_fence(f, arg, p);
    case DRM_NR_TEST_SIGNAL:
        return gpu_test_signal(f, ((const struct drm_test_signal *)arg)->slot);
    case DRM_NR_TEST_SET_CACHE: {
        const struct drm_test_cache *c = arg;
        struct gpu_bo *bo = gpu_bo_get(f, c->handle);
        if (!bo) return -C3_EINVAL;
        long r = gpu_bo_set_cache(bo, (enum gpu_cache)c->cache);
        gpu_bo_put(bo);
        return r;
    }
#endif
    default:
        if (nr >= DRM_NR_SYNCOBJ_CREATE && (f->features & GPU_FEATURE_SYNCOBJ)) return gpu_sync_ioctl(f, nr, arg, p);
        return for_a_display(nr) ? -C3_EACCES : -C3_ENOTTY;
    }
}

bool gpu_file_composer(const struct gpu_file *f) { return composer_may_submit(f->owner); }

static long gpu_ioctl(void *obj, unsigned long req, uint64_t uarg, struct proc *p)
{
    struct gpu_file *f = obj;
    unsigned nr = req & 0xff, size = (req >> 16) & 0x3fff, dir = (unsigned)(req >> 30) & 3;
    uint64_t arg[GPU_ARG_MAX / 8] = { 0 };
    if (p->no_gpu) return -C3_EACCES;       /* as gpu_mmap() */
    if (p != f->owner || p->pid != f->pid) return -C3_EPERM;
    if (g.lost) return -C3_EIO;
    if (((req >> 8) & 0xff) != 'd' || size > sizeof(arg)) return -C3_ENOTTY;
    if ((dir & GPU_IOC_WRITE) && copy_from_user(p, arg, uarg, size)) return -C3_EFAULT;
    task_nokill_enter();                    /* nothing half made is left to a kill */
    long r = nr >= DRM_NR_DRIVER_FIRST && nr < DRM_NR_DRIVER_END ? g.driver->ioctl(f, f->priv, nr, arg, p)
                                                                 : core_ioctl(f, nr, arg, p);
    task_nokill_leave();
    if (!r && (dir & GPU_IOC_READ) && copy_to_user(p, uarg, arg, size)) r = -C3_EFAULT;
    return r;
}

struct gpu_bo *gpu_bo_of(struct proc *p, int fd, uint32_t handle)
{
    const struct fdops *ops;
    void *obj;
    if (!proc_devfile(p, fd, &ops, &obj) || ops != &gpu_ops) return NULL;
    struct gpu_file *f = obj;
    return p == f->owner && p->pid == f->pid ? gpu_bo_get(f, handle) : NULL;
}

const void *gpu_bo_memory(struct gpu_bo *bo)
{
    enum gpu_cache cache;
    /* the kernel reads through its write-back mapping: not a write combining or uncached buffer */
    return !g.lost && bo->map_size && bo->cache == GPU_CACHE_WB ? g.driver->bo_page(bo, 0, &cache) : NULL;
}

const void *gpu_bo_page(struct gpu_bo *bo, uint64_t off)
{
    enum gpu_cache cache;
    if (g.lost || off >= bo->map_size || off % PAGE_SIZE || bo->cache != GPU_CACHE_WB) return NULL;
    return g.driver->bo_page(bo, off, &cache);
}

static const struct fdops gpu_ops = { .open = gpu_open, .close = gpu_close, .ioctl = gpu_ioctl, .mmap = gpu_mmap };

bool gpu_register(const struct gpu_driver *driver)
{
    irq_state_t s = arch_irq_save();
    bool first = !g.driver;
    if (first) g.driver = driver;
    arch_irq_restore(s);
    if (!first) return false;
#ifdef CONFIG_MODULES
    __sync_synchronize();               /* the loader marks the module first and looks for g.driver then */
    if (module_given_up(driver)) {
        gpu_module_lost(driver, sizeof(*driver));
        return false;
    }
#endif
    sem_init(&g.work, 0);
    if (devfile_register("gpu0", &gpu_ops, NULL, PERM_GPU, DEV_NUMBER(GPU_DEV_MAJOR, GPU_DEV_MINOR))) kprintf("[gpu] cannot make /dev/gpu0\n");
    return true;
}
