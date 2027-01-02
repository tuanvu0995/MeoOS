/* The GPU core (proc/gpu.c) and what a GPU driver gives it (docs/graphics/gpu-device.md). The core owns /dev/gpu0, the
 * handle table of each open file, buffer lifetimes, mmap, fences and clean-up; the driver owns what the buffers
 * and commands are. Nothing here assumes virtio. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

struct proc;
struct pci_dev;
struct gpu_file;                        /* one open() of the device */
struct gpu_fence;                       /* one submission's end */
struct gpu_sync;                        /* a sync file: a set of fences */

/* How the CPU caches the pages of a buffer in a program's mapping of it */
enum gpu_cache {
    GPU_CACHE_WB,                       /* write back: the device snoops, or the memory is the host's */
    GPU_CACHE_WC,                       /* write combining */
    GPU_CACHE_UC,                       /* not cached */
    /* only as bo_page()'s answer when the buffer is added: the type is chosen later, once (gpu_bo_set_cache(),
     * or write back at the first mapping) */
    GPU_CACHE_UNSET,
};

/* What a driver offers beyond the core's buffers and sync files (struct gpu_driver.features) */
#define GPU_FEATURE_SYNCOBJ     0x1u        /* DRM syncobjs, binary and timeline, and SYNC_IOC_MERGE */
#define GPU_FEATURE_PRIME       0x2u        /* buffers as descriptors, to share them between files and programs */

/* A buffer. The driver embeds it first in its own structure. It belongs to no file: it lives as long as a handle,
 * a mapping, a descriptor or a submission refers to it, also after the file that made it is closed. */
struct gpu_bo_fence;                    /* the core's: a submission that uses a buffer and has not signalled */
struct gpu_bo {
    struct gpu_file *payer;             /* the core's: whose limit of mapped bytes it counts in, NULL: nobody's */
    struct gpu_bo *charged_next, **charged_link;    /* the core's: the payer's list */
    struct gpu_bo *next;                /* the core's: waiting to be destroyed */
    uint32_t refs;                      /* the core's: handles, mapped ranges, descriptors, submissions */
    bool shared;                        /* the core's: it has been exported */
    uint64_t size;                      /* bytes, a multiple of PAGE_SIZE */
    uint64_t map_size;                  /* bytes mmap() may map; 0: not mappable */
    enum gpu_cache cache;               /* the core's: fixed when added, or once later; see GPU_CACHE_UNSET */
    bool cache_open;                    /* the core's: bo_page() left the type to be chosen */
    struct gpu_bo_fence *fences;        /* the core's: what implicit synchronisation waits for */
};

struct gpu_driver {
    const char *name;                   /* DRM_IOCTL_VERSION */
    int major;
    uint32_t features;                  /* GPU_FEATURE_* */
    /* bytes of mappable buffers one open file may have, read at open(); 0: 192 MB */
    uint64_t max_file_bytes;
    bool (*ready)(void);                /* is there a device to open? */
    /* 0 and *priv, or -errno. close() comes when the file is closed and its submissions have signalled. Buffers
     * made through it may still exist: the driver keeps what bo_page() and bo_free() of those need. */
    int  (*open)(struct gpu_file *f, void **priv);     /* priv: all the driver keeps for one file (contexts) */
    void (*close)(void *priv);
    /* DRM_IOCTL_GET_CAP: 0 and *value, or -errno for a capability it does not know */
    long (*get_cap)(void *priv, uint64_t capability, uint64_t *value);
    /* An ioctl of the driver range (nr 0x40 to 0x9f): 'arg' is the argument in kernel memory, zero filled beyond
     * what the program passed; it is copied back when the request asks for it. 0 or -errno. May sleep. */
    long (*ioctl)(struct gpu_file *f, void *priv, unsigned nr, void *arg, struct proc *p);
    /* The release of a buffer: the last reference is gone, give back the buffer and its memory. May sleep. */
    void (*bo_free)(struct gpu_bo *bo);
    /* The page at byte 'off' (a multiple of PAGE_SIZE, below map_size) as the kernel addresses it; its physical
     * address is virt_to_phys() of it. It stays while the buffer lives. *cache: how mmap() has to map it, the
     * same for every page of a buffer and for the buffer's whole life: a mapping is refused otherwise. With
     * GPU_FEATURE_PRIME a handle of one file can name a buffer that another file's ioctls made. */
    void *(*bo_page)(struct gpu_bo *bo, uint64_t off, enum gpu_cache *cache);
    /* Optional, else NULL (both or neither), for a device that is told which context may use which buffer. An import
     * gave the file with this 'priv' its handle for the buffer: 0, or -errno and the import fails. And the file's
     * handle for it was closed, whoever made the buffer. May sleep. */
    int  (*bo_import)(void *priv, struct gpu_bo *bo);
    void (*bo_close)(void *priv, struct gpu_bo *bo);
    /* The PCI function that programs know the device by (DRM_IOCTL_MEOOS_DEVICE: Mesa picks the chip's figures by
     * its ids). NULL: nothing depends on it, and it is a platform device to them. */
    const struct pci_dev *pci;
};

/* Register the driver behind /dev/gpu0 and the device file itself; once, at boot. False: there is a driver already,
 * the first one stays, or the driver's module was given up while it started. */
bool gpu_register(const struct gpu_driver *driver);
bool gpu_registered(void);              /* also true for a driver that was lost since */
/* The trap handler: the module that occupies these bytes has faulted. If the registered driver is in it, the GPU is
 * given up until the next start (docs/drivers/gpu-driver-module.md, "Giving the GPU up"): every open fence signals as
 * failed, the driver is not called again and no memory it gave to the GPU is used again. */
void gpu_module_lost(const void *start, size_t size);
/* The driver was given up. A driver's task that still runs asks after taking the driver's lock and before it writes
 * to the GPU. */
bool gpu_driver_is_lost(void);
void gpu_virtio_init(void);             /* proc/gpu_virtio.c */

/* ---- memory for the driver ---- */
/* One page for the GPU, zero filled as page_alloc() gives it. The free function keeps the page once the driver was
 * given up: the GPU may still write to it. */
void *gpu_page_alloc(void);
void gpu_page_free(void *page);

/* ---- for the driver, inside its ioctl ---- */
/* Copy what an argument points to. Only for the process that makes the call: -C3_EFAULT for another one. */
int  gpu_from_user(struct proc *p, void *dst, uint64_t uaddr, size_t n);
int  gpu_to_user(struct proc *p, uint64_t uaddr, const void *src, size_t n);
/* The core's word on one file: true if the process that opened it, which is the caller, is the composer the kernel
 * started, also before it opens /dev/compose, and was not given up (docs/graphics/gpu-compositor.md, "Who may compose").
 * Never from anything the program says. It takes the composer's lock: ask before taking a lock of the driver's, and
 * use the answer for this call only. */
bool gpu_file_composer(const struct gpu_file *f);
/* Give the program a handle for a buffer the driver made (size and map_size set). The handle, or -errno with
 * the buffer still the driver's (-ENOMEM: the file's limit of handles or mapped bytes). */
int  gpu_bo_add(struct gpu_file *f, struct gpu_bo *bo);
/* Choose the caching of a buffer left GPU_CACHE_UNSET (WB, WC or UC): 0, also when it has that type already,
 * or -EINVAL when it has another. For a driver's ioctl that names a type, as i915's MMAP_OFFSET does. */
long gpu_bo_set_cache(struct gpu_bo *bo, enum gpu_cache cache);
/* The buffer of a handle with a reference for the caller, or NULL */
struct gpu_bo *gpu_bo_get(struct gpu_file *f, uint32_t handle);
void gpu_bo_ref(struct gpu_bo *bo);     /* one more, for a caller that has one; from any context */
void gpu_bo_put(struct gpu_bo *bo);     /* may sleep: the last reference destroys it here */

/* For the composer (proc/composer.c): the buffer 'handle' of the process's open GPU file 'fd', with a reference
 * for the caller, or NULL; and its first byte as the kernel and the screen address it (NULL: not mappable;
 * a mappable buffer is physically contiguous here). */
struct gpu_bo *gpu_bo_of(struct proc *p, int fd, uint32_t handle);
const void *gpu_bo_memory(struct gpu_bo *bo);
/* For a buffer whose pages need not be contiguous: the page at byte 'off' (a multiple of PAGE_SIZE) as the
 * kernel reads it, or NULL (beyond the buffer, or not cached write-back). It stays while the reference does. */
const void *gpu_bo_page(struct gpu_bo *bo, uint64_t off);

/* ---- buffers and fences of a program, for the display server (gui/gpuwin.c) ---- */
/* The buffer behind a dma-buf descriptor of the process, with a reference for the caller, or NULL */
struct gpu_bo *gpu_bo_of_fd(struct proc *p, int fd);
/* A new dma-buf descriptor of the process for the buffer, read-only, or -errno */
int  gpu_bo_fd(struct gpu_bo *bo, struct proc *p);
/* As gpu_bo_put(), from any context: the clean-up task destroys it */
void gpu_bo_put_later(struct gpu_bo *bo);
/* A sync file of the process with a reference for the caller, or NULL. gpu_sync_done(): 1 once everything in it
 * has signalled, -1 if something in it failed, 0 before. The last two from any context; win_gpu_signalled()
 * (include/win.h) is called after every signal. */
struct gpu_sync *gpu_sync_get(struct proc *p, int fd);
int  gpu_sync_done(const struct gpu_sync *s);
void gpu_sync_put(struct gpu_sync *s);

/* A fence for a submission about to be made. Waits while the file has too many pending; NULL: the process is
 * being ended, no memory, or the driver was given up. Exactly one gpu_fence_signal() follows, from any context,
 * interrupts included. */
struct gpu_fence *gpu_fence_new(struct gpu_file *f);
/* How a submission uses one buffer (gpu_fence_hold()); neither bit: it reads it, after whoever writes it */
#define GPU_HOLD_WRITE          0x1u        /* it writes: after every earlier user */
#define GPU_HOLD_ASYNC          0x2u        /* waits for nobody; later users still wait for it */
/* The submission uses these buffers: each is kept until the fence has signalled, whatever happens to its handle
 * or its file meanwhile. There is no IOMMU, so memory a device may still write must not be given back.
 * 'flags' has GPU_HOLD_* for each handle: what has to be waited for is added to the fence's dependencies
 * (gpu_fence_wait_deps()) and the fence is put on the buffers for later users. NULL: no implicit
 * synchronisation at all. Once per fence, after every gpu_fence_waits_for() and before gpu_fence_fd() and the
 * submission. 0, -EINVAL (no such handle, unknown flag, too late) or -ENOMEM; nothing is kept then. */
int  gpu_fence_hold(struct gpu_fence *fence, const uint32_t *handles, const uint32_t *flags, uint32_t n);
void gpu_fence_signal(struct gpu_fence *fence, bool ok);
/* ---- syncobjs in a submission (GPU_FEATURE_SYNCOBJ) ----
 * Between gpu_fence_new() and the submission the driver says, from what the program passed, which syncobj
 * handles of the file the work waits for and which it signals; 'point' 0 is a binary syncobj. */
/* 0, -ENOENT (no such handle), -EINVAL (nothing has been submitted for that point, or called after
 * gpu_fence_hold() or gpu_fence_fd()) or -ENOMEM */
int  gpu_fence_waits_for(struct gpu_fence *fence, uint32_t handle, uint64_t point);
/* Sleep until everything it waits for has signalled: 0, -EINTR, or -ETIME after 10 s (a hung device). For a
 * device that cannot wait by itself. */
long gpu_fence_wait_deps(struct gpu_fence *fence);
/* The syncobj gets the fence at 'point' once the work is submitted. 0, -ENOENT or -ENOMEM. */
int  gpu_fence_signals(struct gpu_fence *fence, uint32_t handle, uint64_t point);
/* After any gpu_fence_signals(), exactly once: the device has the work (true), or never will (false, the
 * syncobjs stay as they were). Also after the fence has signalled already. */
void gpu_fence_publish(struct gpu_fence *fence, bool submitted);
/* A descriptor of the process that polls POLLIN once the fence has signalled, or -errno. Call it before the
 * fence can signal and go, or after gpu_fence_new() and before the submission; in both cases after every
 * gpu_fence_waits_for() and gpu_fence_hold(). */
int  gpu_fence_fd(struct gpu_fence *fence, struct proc *p);

/* ---- the job queue (proc/gpu_queue.c; docs/graphics/gpu-device.md, "The job queue") ----
 * For a driver whose device takes one job at a time from the processor: the ioctl queues the job and returns, and
 * a task of the core runs it once its fence's dependencies have signalled. Jobs of one file keep their order.
 * The composer's go first, then the program that has had the least GPU time. A driver whose device queues by
 * itself (virtio-gpu) does not need it. */
struct gpu_job_ops {
    /* Give the job to the device. 0: it has it and finish() follows, from the same task; -errno: it has not, and
     * the core signals the fence as failed. */
    int  (*start)(void *ctx, const void *data, struct gpu_fence *fence);
    /* Wait until the device is done with it or gives it up, and signal the fence. False: given up (a hang). */
    bool (*finish)(void *ctx);
    /* Optional, after a job that ran: how long it was queued, being given to the device, and running */
    void (*done)(void *ctx, const void *data, bool composer, uint64_t queued_us, uint64_t start_us, uint64_t run_us);
};

#define GPU_JOB_DATA    96          /* bytes of the driver's own in a job; copied, so no pointer into the caller */

struct gpu_job {
    const struct gpu_job_ops *ops;
    void *ctx;                      /* for the ops */
    struct gpu_file *file;
    uint32_t owner;                 /* the program: its user and application */
    bool composer;                  /* gpu_file_composer()'s answer, asked again before the job runs */
    const void *data;
    uint32_t size;
};

/* Queue the job that 'fence' stands for, after gpu_fence_hold() and gpu_fence_signals(). The call publishes the
 * fence and, whatever fails, signals it: the caller is done with it. With 'wait' it returns only once the job has
 * started, with start()'s answer. 0 or -errno (-EIO: the program hung the device too often). */
int  gpu_queue_push(struct gpu_fence *fence, const struct gpu_job *job, bool wait);
/* Is a job of this file queued or running? And wait until none is. */
bool gpu_queue_busy(const struct gpu_file *f);
void gpu_queue_drain(const struct gpu_file *f);
