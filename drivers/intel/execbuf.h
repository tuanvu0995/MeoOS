/* I915_GEM_EXECBUFFER2 (docs/graphics/intel-render-design.md, "Submission"): everything about a submission that is software.
 * The hardware is behind struct igd_engine. */
#pragma once
#include "context.h"
#include "engine.h"
#include "gpu_abi.h"
#include "gpu.h"

/* 'render' is the file's state, as open() gave it; 'engine' may be NULL. 'arg' is the ioctl's argument in kernel
 * memory. 0 or -errno; -ENODEV when everything is right and there is no engine to run it. */
long igd_execbuffer(const struct igd_mem *mem, const struct igd_engine *engine, struct gpu_file *f, void *render,
                    struct igd_contexts *contexts, const struct drm_i915_gem_execbuffer2 *arg, struct proc *p,
                    bool composer);
