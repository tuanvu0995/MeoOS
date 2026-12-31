/* System calls that install and remove driver modules (include/c3os_syscall.h). Every check on the file, its version
 * and the consent is in kernel/module.c. A restricted process does not get here: proc/restrict.c does not list them. */
#include "kernel.h"
#include "vfs.h"
#include "pathbuf.h"
#include "proc.h"
#include "perm.h"
#include "c3os_syscall.h"
#include "kmod.h"
#include "pkg.h"

#ifdef CONFIG_MODULES
static long change(struct proc *p, const uint64_t *a, bool add)
{
    char name[KMOD_NAME_MAX] = "", repo[PKG_REPO_ID_MAX] = "";
    if (!p->is_system || p->helper || proc_confined(p)) return -C3_EACCES;
    PATH_BUF(what);
    if (!what) return -C3_ENOMEM;
    long r = add ? user_path(p, a[0], what, PERM_ACC_READ, PATH_AS_WRITTEN) : strncpy_from_user(p, what, a[0], KMOD_NAME_MAX);
    if (r >= 0 && add && a[3]) r = strncpy_from_user(p, repo, a[3], sizeof(repo));
    if (r < 0) return r;
    const char *why = module_change(add, what, repo, name);
    if (!why) return 0;
    size_t n = strlen(why) + 1;
    if (a[1] && a[2] >= n && copy_to_user(p, a[1], why, n)) return -C3_EFAULT;
    return -C3_EPERM;
}
static long sys_driver_install(struct proc *p, const uint64_t *a) { return change(p, a, true); }
static long sys_driver_remove(struct proc *p, const uint64_t *a) { return change(p, a, false); }
#else
static long sys_driver_install(struct proc *p, const uint64_t *a) { (void)p; (void)a; return -C3_ENOSYS; }
static long sys_driver_remove(struct proc *p, const uint64_t *a) { (void)p; (void)a; return -C3_ENOSYS; }
#endif

SYSCALL(C3_driver_install, PERM_SYSTEM, sys_driver_install);
SYSCALL(C3_driver_remove, PERM_SYSTEM, sys_driver_remove);
