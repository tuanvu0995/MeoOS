/* The job queue of the GPU core (include/gpu.h; docs/graphics/gpu-device.md, "The job queue"): a driver's submission is
 * queued and its ioctl returns; the task "gpuq" hands the jobs to the driver, one at a time, in the order
 * gpu_sched.c chooses. Every job's fence is signalled: by the driver once it has run, else here as failed.
 *
 * 'lock' guards the schedule and the slots. It is not held while a driver is called. gpu_queue_wake() runs where
 * a fence signals, interrupts off included: it only posts a semaphore. */
#include "gpu_core.h"
#include "gpu_sched.h"

#define DEPS_TIMEOUT_US     10000000u       /* a job whose dependencies take longer ends as failed */
#define RECHECK_MS          100u            /* a queued job's time limit is looked at this often */

struct waiting { sem_t started; int err; };

struct slot {
    struct gpu_job job;                     /* job.data is not used: the copy below is */
    struct gpu_fence *fence;                /* a reference */
    struct waiting *waiting;                /* the submitter, where it waits for the start */
    uint64_t queued_us;
    bool cancelled;
    _Alignas(8) uint8_t data[GPU_JOB_DATA];
};

static struct {
    struct rmutex lock;
    sem_t work;
    bool task;
    volatile bool busy;                     /* a job is queued: a signalled fence is worth a look */
    struct gpu_sched sched;
    struct slot slot[GPU_SCHED_JOBS];
} q = { .lock = RMUTEX_INIT };

void gpu_queue_wake(void)
{
    if (q.busy) sem_post(&q.work);
}

static bool ready(void *arg, int i)
{
    const struct slot *s = &q.slot[i];
    return s->cancelled || gpu_driver_is_lost() || gpu_fence_deps_done(s->fence) ||
           *(uint64_t *)arg - s->queued_us >= DEPS_TIMEOUT_US;
}

/* Why a picked job must not reach the driver, or 0. No lock held: asking about the composer takes its lock. */
static int refusal(const struct slot *s, uint64_t now)
{
    if (gpu_driver_is_lost() || s->cancelled) return -C3_EIO;
    if (!gpu_fence_deps_done(s->fence)) return -C3_ETIME;
    rmutex_lock(&q.lock);
    bool refused = gpu_sched_refused(&q.sched, s->job.owner, now);
    rmutex_unlock(&q.lock);
    if (refused) return -C3_EIO;
    /* the right to go first was the reason it may submit at all: a composer given up since has neither */
    if (s->job.composer && (s->job.file->closed || !gpu_file_composer(s->job.file))) return -C3_EPERM;
    return 0;
}

bool gpu_queue_step(void)
{
    uint64_t now = platform_time_us();
    rmutex_lock(&q.lock);
    int i = gpu_sched_pick(&q.sched, ready, &now);
    rmutex_unlock(&q.lock);
    if (i < 0) return false;
    struct slot *s = &q.slot[i];            /* nobody else touches a running job's, but for 'cancelled' */
    const struct gpu_job_ops *ops = s->job.ops;
    struct gpu_fence *fence = s->fence;
    uint64_t began = platform_time_us(), started = began, ended = began;
    int err = refusal(s, now);
    if (!err) err = ops->start(s->job.ctx, s->data, fence);
    if (err) gpu_fence_signal(fence, false);
    else started = platform_time_us();
    rmutex_lock(&q.lock);                   /* the submitter may have given up on a lost driver */
    if (s->waiting) {
        s->waiting->err = err;
        sem_post(&s->waiting->started);
        s->waiting = NULL;
    }
    rmutex_unlock(&q.lock);
    bool hung = false;
    if (!err) {
        hung = !ops->finish(s->job.ctx);
        ended = platform_time_us();
        if (ops->done && !hung)
            ops->done(s->job.ctx, s->data, s->job.composer, began - s->queued_us, started - began, ended - started);
    }
    rmutex_lock(&q.lock);
    gpu_sched_done(&q.sched, i, ended - began, hung, ended);
    q.busy = !gpu_sched_empty(&q.sched);
    rmutex_unlock(&q.lock);
    gpu_fence_unref(fence);
    return true;
}

static void queue_task(void *arg)
{
    for (;;) {
        while (gpu_queue_step()) { }
        if (q.busy) sem_wait_timeout(&q.work, RECHECK_MS);
        else sem_wait(&q.work);
        while (sem_take(&q.work, 0)) { }
    }
}

int gpu_queue_push(struct gpu_fence *fence, const struct gpu_job *job, bool wait)
{
    struct waiting w = { .err = 0 };
    sem_init(&w.started, 0);
    uint64_t now = platform_time_us();
    task_nokill_enter();                    /* the job may point to this stack until it has started */
    gpu_fence_ref(fence);                   /* ours, for gpu_fence_publish() after the start */
    rmutex_lock(&q.lock);
    int err = 0, i = -1;
    if (job->size > GPU_JOB_DATA) err = -C3_EINVAL;
    else if (gpu_driver_is_lost() || gpu_sched_refused(&q.sched, job->owner, now)) err = -C3_EIO;
    else if (!q.task && !(q.task = task_create("gpuq", queue_task, NULL, 16384, 3, NULL) >= 0)) err = -C3_ENOMEM;
    else if ((i = gpu_sched_add(&q.sched, job->owner, job->composer, job->file, now)) < 0) err = -C3_EBUSY;
    if (!err) {
        struct slot *s = &q.slot[i];
        s->job = *job;
        s->job.data = NULL;
        memcpy(s->data, job->data, job->size);
        gpu_fence_ref(s->fence = fence);
        s->waiting = wait ? &w : NULL;
        s->queued_us = now;
        s->cancelled = false;
        q.busy = true;
        /* syncobjs name the job before anything can run it: a later submission may wait for them */
        if (!wait) gpu_fence_publish(fence, true);
    }
    rmutex_unlock(&q.lock);
    if (err) gpu_fence_signal(fence, false);
    else {
        sem_post(&q.work);
        if (wait) {
            /* not for ever: a task of the queue that faulted in the driver posts nothing */
            while (!sem_wait_timeout(&w.started, RECHECK_MS)) {
                if (!gpu_driver_is_lost()) continue;
                rmutex_lock(&q.lock);
                if (q.slot[i].waiting == &w) q.slot[i].waiting = NULL, w.err = -C3_EIO;
                rmutex_unlock(&q.lock);
                break;
            }
            err = w.err;
        }
    }
    if (wait || i < 0) gpu_fence_publish(fence, !err);
    gpu_fence_unref(fence);
    task_nokill_leave();
    return err;
}

bool gpu_queue_busy(const struct gpu_file *f)
{
    rmutex_lock(&q.lock);
    bool busy = gpu_sched_has(&q.sched, f);
    rmutex_unlock(&q.lock);
    return busy;
}

void gpu_queue_drain(const struct gpu_file *f)
{
    while (gpu_queue_busy(f) && !gpu_driver_is_lost()) task_sleep(1);
}

void gpu_queue_cancel(const struct gpu_file *f)
{
    rmutex_lock(&q.lock);
    for (int i = 0; i < GPU_SCHED_JOBS; i++)
        if (q.sched.job[i].used && q.sched.job[i].stream == f) q.slot[i].cancelled = true;
    rmutex_unlock(&q.lock);
    sem_post(&q.work);
    gpu_queue_drain(f);
}
