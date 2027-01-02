/* Which job of the GPU queue runs next (proc/gpu_queue.c; docs/graphics/gpu-device.md, "The job queue"). Plain bookkeeping
 * for every GPU: no kernel call, the caller supplies the time and serialises the calls. A job belongs to a
 * stream (the open file: its jobs keep their order) and to a program, its 'owner', which is what is shared fairly. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define GPU_SCHED_JOBS          64          /* jobs queued at one time: every open file's pending submissions */
#define GPU_SCHED_OWNERS        64          /* programs known at one time */
#define GPU_SCHED_COMPOSER_RUN  4           /* the composer's jobs in a row while others wait; then one of theirs */
#define GPU_SCHED_HANGS         3           /* this many hung jobs of one program ... */
#define GPU_SCHED_HANG_US       60000000ull /* ... within this long, and it is refused for this long */

struct gpu_sched_owner {
    uint32_t key;
    bool used;
    uint32_t hangs;
    uint64_t time;                          /* GPU time it has had, the measure of whose turn it is */
    uint64_t hang_from, refused_until;
};

struct gpu_sched_job {
    bool used, running, composer;
    uint32_t owner;
    const void *stream;
    uint64_t ticket;
};

struct gpu_sched {
    struct gpu_sched_owner owner[GPU_SCHED_OWNERS];
    struct gpu_sched_job job[GPU_SCHED_JOBS];
    uint64_t tickets, floor;                /* 'floor': the time of the last program that was served */
    uint32_t passed;                        /* the composer's jobs in a row that went before a ready other */
};

/* The job's slot, or -1 when the queue is full */
int  gpu_sched_add(struct gpu_sched *s, uint32_t owner, bool composer, const void *stream, uint64_t now);
/* The slot of the job to run now, marked as running, or -1. Only the oldest job of a stream can run, and only if
 * ready() says so. The composer's go first, at most GPU_SCHED_COMPOSER_RUN in a row while another is ready; else
 * the program that has had the least GPU time, and of two equals the job that came first. */
int  gpu_sched_pick(struct gpu_sched *s, bool (*ready)(void *arg, int slot), void *arg);
/* The job is over: it had the GPU for 'used_us', and 'hung' if the GPU gave it up. Its slot is free again. */
void gpu_sched_done(struct gpu_sched *s, int slot, uint64_t used_us, bool hung, uint64_t now);
bool gpu_sched_refused(const struct gpu_sched *s, uint32_t owner, uint64_t now);
bool gpu_sched_has(const struct gpu_sched *s, const void *stream);
bool gpu_sched_empty(const struct gpu_sched *s);
