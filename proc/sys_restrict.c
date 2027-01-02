/* Restricting a process (docs/security/sandbox-design.md, "Restricted processes"): C3_sbx_restrict, by which a program
 * gives up everything but what it has already opened. What is left is the table in restrict.c.
 *
 * The level belongs to the process (struct proc), never to a task, so it covers every thread. */
#include "proc.h"
#include "memfd.h"
#include "perm.h"

bool proc_restrict(struct proc *p, int level)
{
    if (p->restrict_level) return p->restrict_level == level;       /* one step, one way */
    p->restrict_level = (uint8_t)level;
    p->developer = false;
    p->code &= (uint8_t)~CODE_JIT;                                  /* nothing generated runs from here on */
    return true;
}

static long sys_sbx_restrict(struct proc *p, const uint64_t *a)
{
    if (a[0] != C3_RESTRICT_PLAYER) return -C3_EINVAL;
    if (p->restrict_level) return 0;                    /* the table lets only a player get here again */
    /* Only a process with one thread: another could open a descriptor, map a memfd or make a mapping writable
     * between these checks and the level taking effect. Threads made afterwards are under the level, which is
     * the process's (docs/security/sandbox-design.md, "Threads") */
    if (!proc_wait_alone(p)) return -C3_EBUSY;
    /* memory that is writable and executable would stay so: the program has to give it up first */
    if (vma_any_wx(p) || memfd_maps_writable(p, perm_codec_reader(p)) || !proc_fds_seal(p)) return -C3_EBUSY;
    proc_restrict(p, PROC_PLAYER);
    return 0;
}
SYSCALL(C3_sbx_restrict, PERM_NONE, sys_sbx_restrict);
