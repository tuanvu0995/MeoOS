/* System calls of the graphical session (0x10C0-0x10CF, include/session_syscall.h). The kernel functions
 * behind them trust their caller, so who may call what is decided here:
 *   every app:     the state and the lock count
 *   system apps:   check an account password (their own account, unless they run as root), change the password
 *                  of the account they run as (with the old one), ask for an administrator's consent, lock, log out
 * Nothing here signs in or unlocks: only the person at the screen does that (gui/session.c). */
#include "c3os.h"
#include "session.h"
#include "session_syscall.h"
#include "users.h"
#include "proc.h"
#include "c3os_syscall.h"
#include "monocypher.h"     /* crypto_wipe() */

static long sys_session_state(struct proc *p, const uint64_t *a)
{
    return (long)session_state_locks();
}
SYSCALL(C3_session_state, PERM_NONE, sys_session_state);

static long sys_session_verify(struct proc *p, const uint64_t *a)
{
    char name[USER_NAME_MAX], pw[USER_PASSWORD_MAX + 1];
    struct user me;
    int wait = 0;
    if (!p->is_system) return -C3_EACCES;
    long r = strncpy_from_user(p, name, a[0], sizeof(name));
    if (r < 0) return -C3_EINVAL;
    /* somebody who is not root learns nothing about another account, not even how long it has to wait */
    if (current_task->uid && (user_by_uid(current_task->uid, &me) || strcmp(me.name, name))) return -C3_EACCES;
    r = strncpy_from_user(p, pw, a[1], sizeof(pw));     /* a longer password is refused, never cut short */
    if (r >= 0) r = -session_verify(name, pw, &wait);   /* 0 right, 1 wrong, 2 wait */
    else r = -C3_EINVAL;
    crypto_wipe(pw, sizeof(pw));
    if (r >= 0 && a[2] && copy_to_user(p, a[2], &wait, sizeof(wait))) return -C3_EFAULT;
    return r;
}
SYSCALL(C3_session_verify, PERM_SYSTEM, sys_session_verify);

static long sys_session_admin(struct proc *p, const uint64_t *a)
{
    char action[24], target[SESSION_ADMIN_TARGET_MAX];
    if (!p->is_system) return -C3_EACCES;
    if (strncpy_from_user(p, action, a[0], sizeof(action)) < 0 || strncpy_from_user(p, target, a[1], sizeof(target)) < 0)
        return -C3_EINVAL;
    return session_admin_request(action, target);
}
SYSCALL(C3_session_admin, PERM_SYSTEM, sys_session_admin);

static long sys_session_password(struct proc *p, const uint64_t *a)
{
    char name[USER_NAME_MAX], old[USER_PASSWORD_MAX + 1], new[USER_PASSWORD_MAX + 1];
    int wait = 0;
    if (!p->is_system) return -C3_EACCES;
    if (strncpy_from_user(p, name, a[0], sizeof(name)) < 0) return -C3_EINVAL;
    /* a longer password is refused, never cut short */
    long r = strncpy_from_user(p, old, a[1], sizeof(old));
    if (r >= 0) r = strncpy_from_user(p, new, a[2], sizeof(new));
    r = r < 0 ? -C3_EINVAL : -session_change_password(name, old, new, &wait);
    crypto_wipe(old, sizeof(old));
    crypto_wipe(new, sizeof(new));
    if (r >= 0 && a[3] && copy_to_user(p, a[3], &wait, sizeof(wait))) return -C3_EFAULT;
    return r;
}
SYSCALL(C3_session_password, PERM_SYSTEM, sys_session_password);

static long sys_session_lock(struct proc *p, const uint64_t *a)
{
    if (!p->is_system) return -C3_EACCES;
    return session_lock() ? -C3_EINVAL : 0;
}
SYSCALL(C3_session_lock, PERM_SYSTEM, sys_session_lock);

static long sys_session_idle_inhibit(struct proc *p, const uint64_t *a)
{
    if (!p->is_system || p->restrict_level) return -C3_EACCES;
    return session_idle_inhibit((int)a[0], a[1] != 0) ? -C3_EINVAL : 0;
}
SYSCALL(C3_session_idle_inhibit, PERM_SYSTEM, sys_session_idle_inhibit);

static long sys_session_logout(struct proc *p, const uint64_t *a)
{
    if (!p->is_system) return -C3_EACCES;
    return session_logout() ? -C3_EPERM : 0;     /* session_logout() checks the caller's uid itself */
}
SYSCALL(C3_session_logout, PERM_SYSTEM, sys_session_logout);
