/* The contexts of one open file (I915_GEM_CONTEXT_*; docs/graphics/intel-render-design.md, "Contexts"). Bookkeeping only:
 * what a context is, for submission to use when it is written. No register is touched. */
#pragma once
#include "render_mem.h"

#define IGD_CONTEXTS        64      /* a file may make this many; context 0 is there without asking */
#define IGD_CONTEXT_ENGINES 64      /* engines in one context's map: what execbuffer2's index can name */

struct igd_context {
    uint8_t used, recoverable;
    uint8_t engines;                            /* 0: no map, execbuffer2 names a legacy ring */
    uint8_t engine_class[IGD_CONTEXT_ENGINES];  /* I915_ENGINE_CLASS_*, instance 0 */
};

struct igd_contexts {
    struct igd_context context[1 + IGD_CONTEXTS];       /* by id; guarded by the machine's lock */
};

void igd_contexts_init(struct igd_contexts *c);         /* 'c' is zeroed */

/* 'arg' is the ioctl's argument in kernel memory, 'p' the caller, for what the argument points to. 0 or -errno;
 * -ENOTTY for an ioctl that is not one of these. */
/* The engine a submission in context 'id' runs on: 'ring' is the low bits of execbuffer2's flags, an index into
 * the context's engine map or, without a map, a legacy ring. 0, -ENOENT (no such context) or -EINVAL. */
long igd_context_engine(const struct igd_mem *mem, struct igd_contexts *c, uint32_t id, uint32_t ring,
                        uint8_t *engine_class);

long igd_context_ioctl(const struct igd_mem *mem, struct igd_contexts *c, unsigned nr, void *arg, struct proc *p);
