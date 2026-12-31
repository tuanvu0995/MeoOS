/* System calls of the permission sandbox (0x1050-0x105F, include/sandbox.h). The kernel functions behind them
 * trust their caller, so who may call what is decided here:
 *   every app:            its own standing (status, request, info)
 *   system apps:          the app table, another app's standing (the keychain app)
 *   System Settings only: changing grants
 *   System Settings only: the Developer switch (any app may read its user's)
 * Grants are per user: every call here means the user the caller runs as (the signed-in user for Settings
 * and the keychain app).
 *   permd only:           the first-use prompt */
#include "c3os.h"
#include "sandbox.h"
#include "proc.h"
#include "c3os_syscall.h"
#include "pathbuf.h"

static bool is_app(const struct proc *p, const char *id) { return p->is_system && !strcmp(p->app_id, id); }

static long get_id(struct proc *p, uint64_t uaddr, char *id)
{
    long r = strncpy_from_user(p, id, uaddr, 32);
    return r < 0 ? -C3_EINVAL : 0;
}

static long sys_sbx_status(struct proc *p, const uint64_t *a)
{
    return sbx_check(sbx_current(), current_task->uid, (int)a[0]);
}
SYSCALL(C3_sbx_status, PERM_NONE, sys_sbx_status);

static long sys_sbx_request(struct proc *p, const uint64_t *a)
{
    int perm = (int)a[0];
    if (perm < 0 || perm >= SBX_COUNT) return SBX_DENY;
    return sbx_ask(perm) ? SBX_ALLOW : SBX_DENY;
}
SYSCALL(C3_sbx_request, PERM_NONE, sys_sbx_request);

static long sys_sbx_apps(struct proc *p, const uint64_t *a)
{
    if (!p->is_system) return -C3_EACCES;
    int n = sbx_app_count();
    for (int i = 0; i < n && (uint64_t)i < a[1]; i++) {
        struct sbx_app_info info;
        sbx_app_info(i, current_task->uid, &info);
        if (copy_to_user(p, a[0] + (uint64_t)i * sizeof(info), &info, sizeof(info))) return -C3_EFAULT;
    }
    return n;
}
SYSCALL(C3_sbx_apps, PERM_NONE, sys_sbx_apps);

static long sys_sbx_set(struct proc *p, const uint64_t *a)
{
    char id[32];
    if (!is_app(p, SBX_APP_SETTINGS)) return -C3_EACCES;
    if (get_id(p, a[0], id)) return -C3_EINVAL;
    int h = sbx_find(id);
    if (h < 0) return -C3_ENOENT;
    if (a[2] > SBX_ASK) return -C3_EINVAL;
    int r = a[2] == SBX_ASK ? sbx_unset(h, current_task->uid, (int)a[1])
                            : sbx_set(h, current_task->uid, (int)a[1], a[2] == SBX_ALLOW);
    return r ? -C3_EINVAL : 0;
}
SYSCALL(C3_sbx_set, PERM_NONE, sys_sbx_set);

static long sys_sbx_reset(struct proc *p, const uint64_t *a)
{
    char id[32];
    if (!is_app(p, SBX_APP_SETTINGS)) return -C3_EACCES;
    if (get_id(p, a[0], id)) return -C3_EINVAL;
    int h = sbx_find(id);
    return h < 0 ? -C3_ENOENT : sbx_reset(h, current_task->uid) ? -C3_EINVAL : 0;
}
SYSCALL(C3_sbx_reset, PERM_NONE, sys_sbx_reset);

static long sys_sbx_reset_all(struct proc *p, const uint64_t *a)
{
    if (!is_app(p, SBX_APP_SETTINGS)) return -C3_EACCES;
    sbx_reset_user(current_task->uid);
    return 0;
}
SYSCALL(C3_sbx_reset_all, PERM_NONE, sys_sbx_reset_all);

static long sys_sbx_query(struct proc *p, const uint64_t *a)
{
    char id[32];
    if (!p->is_system) return -C3_EACCES;
    if (get_id(p, a[0], id)) return -C3_EINVAL;
    return sbx_query(id, current_task->uid, (int)a[1]);
}
SYSCALL(C3_sbx_query, PERM_NONE, sys_sbx_query);

static long sys_sbx_request_for(struct proc *p, const uint64_t *a)
{
    char id[32];
    if (!p->is_system) return -C3_EACCES;
    if (get_id(p, a[0], id)) return -C3_EINVAL;
    return sbx_request_for(id, current_task->uid, (int)a[1]);
}
SYSCALL(C3_sbx_request_for, PERM_NONE, sys_sbx_request_for);

static long sys_sbx_prompt_wait(struct proc *p, const uint64_t *a)
{
    struct sbx_prompt q;
    if (!is_app(p, SBX_APP_PROMPT)) return -C3_EACCES;
    int r = sbx_prompt_wait(&q, a[1] > 5000 ? 5000 : (uint32_t)a[1]);
    if (r == 1 && copy_to_user(p, a[0], &q, sizeof(q))) return -C3_EFAULT;
    return r;
}
SYSCALL(C3_sbx_prompt_wait, PERM_NONE, sys_sbx_prompt_wait);

static long sys_sbx_prompt_answer(struct proc *p, const uint64_t *a)
{
    if (!is_app(p, SBX_APP_PROMPT)) return -C3_EACCES;
    sbx_prompt_answer((uint32_t)a[0], (int)a[1]);
    return 0;
}
SYSCALL(C3_sbx_prompt_answer, PERM_NONE, sys_sbx_prompt_answer);

static long sys_sbx_developer(struct proc *p, const uint64_t *a)
{
    if (a[0] == SBX_DEV_GET) return perm_developer_enabled(current_task->uid);
    if (!is_app(p, SBX_APP_SETTINGS)) return -C3_EACCES;
    if (a[0] == SBX_DEV_ON) return sbx_developer_on();
    if (a[0] == SBX_DEV_OFF) return sbx_set_developer(current_task->uid, false) ? -C3_EIO : 0;
    return -C3_EINVAL;
}
SYSCALL(C3_sbx_developer, PERM_NONE, sys_sbx_developer);

static long sys_sbx_info(struct proc *p, const uint64_t *a)
{
    PATH_BUF(buf);
    int n;
    if (!buf) return -C3_ENOMEM;
    switch (a[0]) {
    case SBX_INFO_SELF:    return !p->is_system;
    case SBX_INFO_VERSION: return sbx_version();
    case SBX_INFO_APP_DIR: n = sbx_app_dir(buf, VPATH_MAX); break;
    case SBX_INFO_HOME:    n = sbx_home(buf, VPATH_MAX); break;
    case SBX_INFO_PROMPT_PENDING:
        return is_app(p, SBX_APP_PROMPT) ? sbx_prompt_pending((uint32_t)a[1]) : -C3_EACCES;
    default:               return -C3_EINVAL;
    }
    if (n <= 0) return -C3_ENOENT;
    if ((uint64_t)n + 1 > a[2]) return -C3_ERANGE;
    return copy_to_user(p, a[1], buf, (size_t)n + 1) ? -C3_EFAULT : n;
}
SYSCALL(C3_sbx_info, PERM_NONE, sys_sbx_info);
