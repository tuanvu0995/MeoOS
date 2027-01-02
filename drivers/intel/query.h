/* What a program asks about the chip before it uses it: I915_GETPARAM and I915_QUERY
 * (docs/graphics/intel-render-design.md, "What the chip is"). Software only: no register is read. */
#pragma once
#include "render.h"

/* 'arg' is the ioctl's argument in kernel memory, 'p' the caller, for what the argument points to. 0 or -errno;
 * -ENOTTY for an ioctl that is not one of these. */
long igd_query_ioctl(const struct igd_mem *mem, const struct igd_gpu_info *info, unsigned nr, void *arg,
                     struct proc *p);
