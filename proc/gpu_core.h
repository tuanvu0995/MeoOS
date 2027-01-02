/* Inside the GPU core (proc/gpu.c, proc/gpu_sync.c; docs/graphics/gpu-device.md): what its two files share. Drivers and
 * programs see include/gpu.h and include/gpu_abi.h only. */
#pragma once
#include "proc.h"
#include "gpu.h"
#include "gpu_abi.h"
#include "ksync.h"

#define GPU_HANDLES         1024            /* buffers per file */
#define GPU_SYNCOBJS        4096            /* syncobjs per file */

struct gpu_syncobj;
struct gpu_signal;                          /* a syncobj that a submission will signal */

struct gpu_file {
    bool used, closed, drained, shut;       /* the slot; fd closed; handles dropped; driver->close() called */
    int pid;
    const struct proc *owner;
    void *priv;
    uint32_t features;                      /* GPU_FEATURE_* this file has: the driver's */
    struct gpu_bo *handle[GPU_HANDLES];     /* handle n is handle[n - 1] */
    uint32_t handles;                       /* no handle above this one is in use: where a search ends */
    struct gpu_syncobj **sync;              /* GPU_SYNCOBJS of them, handle n is sync[n - 1]; NULL until used */
    uint32_t sync_free;                     /* no slot of sync below this one is free: where a search begins */
    struct gpu_bo *charged;                 /* the buffers this file pays for */
    struct gpu_file *lingering_next;        /* closed, its slot given up, still paying for some */
    bool lingering;
    uint64_t mapped;                        /* bytes of mappable buffers it pays for */
    uint64_t mapped_max;                    /* the most of them: the driver's max_file_bytes at open */
    volatile uint32_t pending;              /* submissions not signalled */
    uint32_t fences;                        /* fences not yet given back by the task */
    sem_t permits;                          /* GPU_PENDING - pending */
    uint64_t closed_us;
#ifdef C3_TESTS
    struct gpu_fence *test_fence[GPU_TEST_FENCES];    /* DRM_IOCTL_TEST_FENCE */
#endif
};

struct gpu_fence {
    struct gpu_file *file;                  /* not to be followed once the task has given the fence back */
    struct gpu_fence *next;                 /* in the task's list; before it has signalled: of the open ones */
    struct gpu_fence **link;                /* what points to it in the list of the open ones */
    uint32_t refs;
    volatile bool signalled, ok;
    bool sealed;                            /* others can reach it: it takes no more dependencies */
    struct gpu_bo **held;                   /* what the submission uses */
    uint32_t nheld;
    struct gpu_fence **deps;                /* what it waits for */
    uint32_t ndeps;
    struct gpu_signal *signals;             /* until gpu_fence_publish() */
};

void gpu_lock(void);                        /* the core's lock: handle tables, counts, syncobjs */
void gpu_unlock(void);
void gpu_fence_ref(struct gpu_fence *x);
void gpu_fence_unref(struct gpu_fence *x);
/* The object behind descriptor fd of p, with a reference for the caller, or NULL where fd is not of these ops.
 * It does not touch the descriptor the running system call holds (proc_fd() would let go of it).
 *
 * Safe against close(), dup3() and another thread on another core: the descriptor table is only changed with
 * interrupts masked, which holds the kernel lock (docs/kernel/smp.md), and a slot is emptied or replaced there before
 * its object is closed. So under the same mask a slot either still has its reference, and ref() adds one before
 * it can be given up, or it no longer names the object. The caller drops its reference on every path, and is in
 * a nokill section while it has one, so that the end of the process cannot strand it. */
void *gpu_fd_object(struct proc *p, int fd, const struct fdops *ops);

/* proc/gpu_sync.c */
bool gpu_sync_is(const struct fdops *ops);          /* a sync file's or a syncobj's descriptor */
long gpu_sync_ioctl(struct gpu_file *f, unsigned nr, void *arg, struct proc *p);
void gpu_sync_retire_fence(struct gpu_fence *x);    /* the clean-up task: drop what the fence still refers to */
void gpu_sync_close_file(struct gpu_file *f);       /* the clean-up task: every syncobj handle goes */
/* Sleep until every fence of the list, which ends with NULL, has signalled. 0, -EINTR, or -EIO: the GPU was given up. */
long gpu_sync_wait_all(struct gpu_fence **fences);
void gpu_sync_signalled(void);                      /* a fence has signalled: from any context */
/* x waits for 'dep' too, once; 0 or -ENOMEM. With the core's lock held. */
int  gpu_fence_depend(struct gpu_fence *x, struct gpu_fence *dep);
/* A descriptor of a new sync file of these fences, or -errno */
int  gpu_sync_file_new(struct proc *p, struct gpu_fence *const *fences, uint32_t n);
/* The fences of the sync file behind 'fd', each with a reference: their number, -EINVAL or -ENOMEM */
int  gpu_sync_file_fences(struct proc *p, int fd, struct gpu_fence **out, uint32_t room);

/* proc/gpu_sync.c: has everything the fence waits for signalled? */
bool gpu_fence_deps_done(const struct gpu_fence *x);
/* proc/gpu_queue.c */
void gpu_queue_wake(void);                  /* a fence has signalled: from any context */
void gpu_queue_cancel(const struct gpu_file *f);    /* queued jobs of a file being closed fail; waits */
bool gpu_queue_step(void);                  /* run the next job, if one is ready: the queue's task, and its test */

/* proc/gpu_resv.c */
void gpu_resv_release(struct gpu_fence *x);         /* the clean-up task: the buffers of a signalled fence */
void gpu_resv_destroy(struct gpu_bo *bo);           /* the buffer goes: so do the fences still on it */
long gpu_resv_ioctl(struct gpu_bo *bo, struct proc *p, unsigned long req, uint64_t uarg);
#ifdef C3_TESTS
long gpu_test_fence(struct gpu_file *f, struct drm_test_fence *a, struct proc *p);
long gpu_test_signal(struct gpu_file *f, uint32_t slot);
void gpu_test_close(struct gpu_file *f);
#endif
