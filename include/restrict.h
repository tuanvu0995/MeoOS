/* restrict.h - the table of what a restricted or masked process may ask for (proc/restrict.c). No kernel types here:
 * the table is also built and tested on the host (tests/host/restrict_test.c).
 *
 * Two things narrow a process, and a call must pass both:
 *   - its level: a level is not "more" or "less" than another one, each has its own entries. A process moves once,
 *     from unrestricted to one level, and stays there (docs/security/sandbox-design.md, "Restricted processes");
 *   - its rights mask: rights taken away when it was started, inherited by its children (docs/packages/helpers.md). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "c3os_syscall.h"

enum {
    PROC_UNRESTRICTED = 0,
    PROC_COMPUTE = 1,                       /* a helper started with C3_SPAWN_NO_PERMS */
    PROC_PLAYER = C3_RESTRICT_PLAYER,       /* a program that restricted itself to play what it had opened */
    PROC_SERVER = 3,                        /* a file server confined to its folders (proc/confine.c) */
};

/* The bits of the rights mask are the C3_SPAWN_* flags that set them */
#define PROC_NO_FILES   C3_SPAWN_NO_FILES
#define PROC_NO_NET     C3_SPAWN_NO_NET
#define PROC_NO_WINDOWS C3_SPAWN_NO_WINDOWS
#define PROC_NO_SPAWN   C3_SPAWN_NO_SPAWN

/* May a process with this level and rights mask make system call `nr` with these arguments? Only asked about a
 * process that has a level or a mask: for level and deny both 0 the answer is false. */
bool restrict_allows(int level, unsigned deny, uint64_t nr, const uint64_t *args);
