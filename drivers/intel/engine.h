/* What runs a submission on the GPU (docs/graphics/intel-render-design.md, "Submission"): execlists.c on the hardware, a
 * mock in render_test. Without one, EXECBUFFER2 checks and binds, then fails. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct gpu_fence;

struct igd_job {
    const void *file;           /* with 'context': which context this is, for its image and ring */
    uint32_t context;
    uint8_t engine_class;       /* I915_ENGINE_CLASS_* */
    uint64_t pml4;              /* physical address of the file's address space */
    uint64_t batch;             /* GPU address of the first command */
    uint32_t owner;             /* the program that asks: its user and application (turns.h) */
    bool composer;              /* the core's word on the file, for this submission (gpu_file_composer()) */
    bool program;               /* asked for by a program without root (set by admit()) */
};

#define IGD_ALL_CONTEXTS    UINT32_MAX

struct igd_engine {
    void *ctx;
    /* In the caller's own process, before the job is queued; NULL: every job is queued. -errno: refused, the
     * program hears it from EXECBUFFER2. 0: queue it. 1: queue it and wait until it has started, since it may
     * still fail in a way the program must hear (no image yet). */
    int (*admit)(void *ctx, struct igd_job *job);
    /* From the core's queue task (or a test command). 0: the GPU has the job, and finish() must follow, from the
     * same task. -errno: it has not, and the fence is the caller's to signal. 'job' is gone after the call. */
    int (*submit)(void *ctx, const struct igd_job *job, struct gpu_fence *fence);
    /* Wait until the GPU is done with the job or gives it up, then signal its fence, once. False: given up. */
    bool (*finish)(void *ctx);
    /* may the GPU still be running anything in this address space? */
    bool (*busy)(void *ctx, uint64_t pml4);
    /* 'context' of 'file' (or IGD_ALL_CONTEXTS) is gone: drop what the engine keeps for it. May sleep. */
    void (*release)(void *ctx, const void *file, uint32_t context);
    /* how many jobs of this context the engine gave up on */
    uint32_t (*resets)(void *ctx, const void *file, uint32_t context);
    /* The render engine's timestamp, or -errno. 'composer' as in struct igd_job. NULL: cannot be asked. */
    int (*timestamp)(void *ctx, bool composer, uint64_t *value);
    /* The GPU is lost: nothing runs until the machine restarts, and nothing it was given may be reused. NULL: never. */
    bool (*lost)(void *ctx);
};
