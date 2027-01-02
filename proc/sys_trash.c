/* The C3_trash system call: an app moves one item to the Trash (docs/system/trash.md). The work is fs/trash.c;
 * this is the gate. The sandbox decides on the item's own path, as for a delete; the trash folders stay
 * closed to installed apps, and what goes into them is written by the kernel. */
#include "proc.h"
#include "c3os_syscall.h"
#include "trash.h"
#include "pathbuf.h"

static long sys_trash(struct proc *p, const uint64_t *a)
{
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    long r = user_path(p, a[0], abs, PERM_ACC_WRITE, PATH_NAME);       /* copies the path in, resolves it, asks the sandbox */
    return r ? r : trash_put(abs);
}
SYSCALL(C3_trash, PERM_NONE, sys_trash);
