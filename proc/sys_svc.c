/* The service manager as seen by processes: system call 0x1088 (include/svc_syscall.h). Only the switch of an
 * app's task is a call; what services there are is read from /proc/services. */
#include "proc.h"
#include "session.h"
#include "svc_syscall.h"
#include "service.h"
#include "pkg.h"
#include "sandbox.h"

static long sys_svc_switch(struct proc *p, const uint64_t *a)
{
    char name[PKG_ID_MAX + PKG_TASK_NAME_MAX];      /* "<app id>.<task>" */
    int uid = current_task->uid;
    /* the switches are the machine's: System Settings, for the user at the unlocked screen */
    if (!p->is_system || (uid && (strcmp(p->app_id, SBX_APP_SETTINGS) || session_state() != SESSION_ACTIVE || session_uid() != uid)))
        return -C3_EACCES;
    long n = strncpy_from_user(p, name, a[0], sizeof(name));
    if (n < 0) return n == -C3_EFAULT ? n : -C3_ENOENT;
    int r = svc_switch_task(name, a[1] != 0);
    return !r ? 0 : r == -3 ? -C3_EIO : -C3_ENOENT;
}
SYSCALL(C3_svc_switch, PERM_NONE, sys_svc_switch);
