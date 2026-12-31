/* System calls for installed apps (numbers and return convention: include/pkg.h). Thin wrappers: every check on
 * a package, an id or the caller's rights is in kernel/pkg.c; this file only moves arguments across the user
 * boundary, and hides the other installed apps from every caller that is not a system app (may_see). Install and
 * remove are behind the "system" permission class, which the system call gate checks before the handler runs, so a
 * caller without it learns nothing about an id; pkg_install/pkg_remove also refuse callers that are not root. */
#include "kernel.h"
#include "vfs.h"
#include "pathbuf.h"
#include "proc.h"
#include "perm.h"
#include "c3os_syscall.h"
#include "pkg.h"
#include "appicon.h"

static long give(struct proc *p, uint64_t uout, const struct pkg_info *info, int err)
{
    if (!err && copy_to_user(p, uout, info, sizeof(*info))) return -C3_EFAULT;
    return -err;                                /* PKG_E_* are negative: the caller sees a positive number */
}

static long get_id(struct proc *p, uint64_t uid_str, char id[PKG_ID_MAX])
{
    long r = strncpy_from_user(p, id, uid_str, PKG_ID_MAX);
    if (r == -C3_EFAULT) return r;
    return r < 0 || !pkg_id_ok(id) ? -(long)PKG_E_ID : 0;
}

/* The one rule about who may learn that an app is installed: a system app may ask about every app, any other caller
 * only about itself. The caller's id is the one the loader gave the process, never something it passes in. For
 * every other id the answer is the same as for an id that does not exist. */
static bool may_see(const struct proc *p, const char *id) { return p->is_system || !strcmp(id, p->app_id); }

static long sys_pkg_list(struct proc *p, const uint64_t *a)
{
    struct pkg_info info;
    if (a[0] >= PKG_MAX_APPS) return -(long)PKG_E_NOTFOUND;
    if (p->is_system) return give(p, a[1], &info, pkg_list((int)a[0], &info));
    return give(p, a[1], &info, a[0] ? PKG_E_NOTFOUND : pkg_info(p->app_id, &info));      /* a list of one: itself */
}
SYSCALL(C3_pkg_list, PERM_NONE, sys_pkg_list);

static long sys_pkg_info(struct proc *p, const uint64_t *a)
{
    char id[PKG_ID_MAX];
    struct pkg_info info;
    long r = get_id(p, a[0], id);
    return r ? r : give(p, a[1], &info, may_see(p, id) ? pkg_info(id, &info) : PKG_E_NOTFOUND);
}
SYSCALL(C3_pkg_info, PERM_NONE, sys_pkg_info);

static long sys_pkg_generation(struct proc *p, const uint64_t *a) { return (long)pkg_generation(); }
SYSCALL(C3_pkg_generation, PERM_NONE, sys_pkg_generation);

/* Has a program room for this icon? One built for ABI 10 or older gave a buffer of APPICON_V2_BYTES. */
static bool icon_fits(const uint8_t *icon, bool abi10)
{
    return !abi10 || appicon_length(icon) <= APPICON_V2_BYTES;
}

static long install_call(struct proc *p, const uint64_t *a, bool abi10)
{
    PATH_BUF(abs);
    if (!abs) return -(long)PKG_E_NOMEM;
    struct pkg_info info;
    if (a[1] & ~(uint64_t)(PKG_F_FORCE | PKG_F_VERIFY_ONLY | PKG_F_BACKGROUND)) return -C3_EINVAL;
    long r = user_path(p, a[0], abs, PERM_ACC_READ, PATH_AS_WRITTEN);        /* copied in, made absolute, checked by the sandbox */
    if (r) return r == -C3_EFAULT || r == -C3_EACCES ? r : -(long)PKG_E_IO;
    if (a[1] & PKG_F_BACKGROUND)                            /* the result comes through pkg_progress */
        return -(long)pkg_start(abs, (unsigned)a[1] & ~(unsigned)PKG_F_BACKGROUND);
    uint8_t *icon = a[3] ? kmalloc(APPICON_BYTES) : NULL;
    if (a[3] && !icon) return -(long)PKG_E_NOMEM;
    memset(&info, 0, sizeof(info));
    int err = pkg_install(abs, (unsigned)a[1], &info, icon);
    if (!err && icon && info.icon && !icon_fits(icon, abi10)) info.icon = 0;
    /* the id and name are filled in as soon as the header was readable, also when the install is refused */
    if (a[2] && copy_to_user(p, a[2], &info, sizeof(info))) r = -C3_EFAULT;
    if (!r && !err && icon && info.icon && copy_to_user(p, a[3], icon, appicon_length(icon))) r = -C3_EFAULT;
    kfree(icon);
    return r ? r : -err;
}
static long sys_pkg_install(struct proc *p, const uint64_t *a) { return install_call(p, a, false); }
static long sys_pkg_install_abi10(struct proc *p, const uint64_t *a) { return install_call(p, a, true); }
SYSCALL(C3_pkg_install, PERM_SYSTEM, sys_pkg_install);
SYSCALL(C3_pkg_install_abi10, PERM_SYSTEM, sys_pkg_install_abi10);

static long sys_pkg_plan(struct proc *p, const uint64_t *a)
{
    PATH_BUF(abs);
    if (!abs) return -(long)PKG_E_NOMEM;
    struct pkg_plan plan;
    long r = user_path(p, a[0], abs, PERM_ACC_READ, PATH_AS_WRITTEN);
    if (r) return r == -C3_EFAULT || r == -C3_EACCES ? r : -(long)PKG_E_IO;
    int err = pkg_plan(abs, &plan);
    if (copy_to_user(p, a[1], &plan, sizeof(plan))) return -C3_EFAULT;      /* filled as far as it got */
    return -err;
}
SYSCALL(C3_pkg_plan, PERM_SYSTEM, sys_pkg_plan);

static long sys_pkg_users(struct proc *p, const uint64_t *a)
{
    char id[PKG_ID_MAX], ids[PKG_MAX_APPS][PKG_ID_MAX];
    long r = get_id(p, a[0], id);
    if (r) return r;
    int n = pkg_users(id, ids, a[2] < PKG_MAX_APPS ? (int)a[2] : PKG_MAX_APPS);
    if (n && copy_to_user(p, a[1], ids, (size_t)n * PKG_ID_MAX)) return -C3_EFAULT;
    return n;
}
SYSCALL(C3_pkg_users, PERM_SYSTEM, sys_pkg_users);

static long sys_pkg_needed_by(struct proc *p, const uint64_t *a)
{
    char abs[VPATH_MAX], ids[PKG_MAX_APPS][PKG_ID_MAX];
    long r = user_path(p, a[0], abs, PERM_ACC_READ, PATH_AS_WRITTEN);
    if (r) return r;
    int n = pkg_needed_by(abs, ids, a[2] < PKG_MAX_APPS ? (int)a[2] : PKG_MAX_APPS);
    if (n && copy_to_user(p, a[1], ids, (size_t)n * PKG_ID_MAX)) return -C3_EFAULT;
    return n;
}
SYSCALL(C3_pkg_needed_by, PERM_SYSTEM, sys_pkg_needed_by);

static long sys_pkg_codecs(struct proc *p, const uint64_t *a)
{
    struct pkg_codecs state;
    char abs[VPATH_MAX];
    switch (a[0]) {
    case PKG_CODECS_STATE:
        pkg_codecs_state(&state);
        return copy_to_user(p, a[1], &state, sizeof(state)) ? -C3_EFAULT : 0;
    case PKG_CODECS_BEGIN:
        return -(long)pkg_codecs_begin();
    case PKG_CODECS_REMOVE:
        return -(long)pkg_codecs_remove();
    case PKG_CODECS_COMMIT: {
        long r = user_path(p, a[1], abs, PERM_ACC_READ, PATH_AS_WRITTEN);
        return r ? r : -(long)pkg_codecs_commit(abs);
    }
    default:
        return -C3_EINVAL;
    }
}
SYSCALL(C3_pkg_codecs, PERM_SYSTEM, sys_pkg_codecs);

/* ---- repositories: the list and its signature come from the program, which downloaded them ---- */
#define LIST_BYTES (256u * 1024)        /* REPO_LIST_MAX */

static long give_list(struct proc *p, const uint64_t *a, const char *name, bool add)
{
    size_t n = a[2];
    uint8_t sig[64];
    if (!n || n > LIST_BYTES) return -(long)PKG_E_REPO_LIST;
    char *list = kmalloc(n);
    if (!list) return -(long)PKG_E_NOMEM;
    long r = copy_from_user(p, list, a[1], n) || copy_from_user(p, sig, a[3], sizeof(sig)) ? -C3_EFAULT : 0;
    if (!r) r = -(long)(add ? pkg_repo_add(name, list, n, sig) : pkg_repo_update(name, list, n, sig));
    kfree(list);
    return r;
}

static long sys_pkg_repo_add(struct proc *p, const uint64_t *a)
{
    char url[PKG_REPO_URL_MAX];
    long r = strncpy_from_user(p, url, a[0], sizeof(url));
    return r < 0 || r >= (long)sizeof(url) ? -(long)PKG_E_REPO : give_list(p, a, url, true);
}
SYSCALL(C3_pkg_repo_add, PERM_SYSTEM, sys_pkg_repo_add);

static long repo_id(struct proc *p, uint64_t user, char id[PKG_REPO_ID_MAX])
{
    long r = strncpy_from_user(p, id, user, PKG_REPO_ID_MAX);
    return r < 0 || r >= PKG_REPO_ID_MAX ? -(long)PKG_E_NOTFOUND : 0;
}

static long sys_pkg_repo_update(struct proc *p, const uint64_t *a)
{
    char id[PKG_REPO_ID_MAX];
    long r = repo_id(p, a[0], id);
    return r ? r : give_list(p, a, id, false);
}
SYSCALL(C3_pkg_repo_update, PERM_SYSTEM, sys_pkg_repo_update);

static long sys_pkg_repo_remove(struct proc *p, const uint64_t *a)
{
    char id[PKG_REPO_ID_MAX];
    long r = repo_id(p, a[0], id);
    return r ? r : -(long)pkg_repo_remove(id);
}
SYSCALL(C3_pkg_repo_remove, PERM_SYSTEM, sys_pkg_repo_remove);

static long sys_pkg_repo_get(struct proc *p, const uint64_t *a)
{
    struct pkg_repo repo;
    int err = a[0] < 1024 ? pkg_repo_get((int)a[0], &repo) : PKG_E_NOTFOUND;
    if (!err && copy_to_user(p, a[1], &repo, sizeof(repo))) return -C3_EFAULT;
    return -err;
}
SYSCALL(C3_pkg_repo_get, PERM_SYSTEM, sys_pkg_repo_get);

static long sys_pkg_repo_text(struct proc *p, const uint64_t *a)
{
    char id[PKG_REPO_ID_MAX];
    long r = repo_id(p, a[0], id);
    if (r) return -C3_ENOENT;
    char *list = kmalloc(LIST_BYTES);
    if (!list) return -C3_ENOMEM;
    int n = pkg_repo_text(id, list, LIST_BYTES);
    r = n < 0 ? -C3_ENOENT : (long)((size_t)n < a[2] ? (size_t)n : a[2]);
    if (r > 0 && copy_to_user(p, a[1], list, (size_t)r)) r = -C3_EFAULT;
    kfree(list);
    return r;
}
SYSCALL(C3_pkg_repo_text, PERM_SYSTEM, sys_pkg_repo_text);

static long sys_pkg_source(struct proc *p, const uint64_t *a)
{
    char id[PKG_ID_MAX], repo[PKG_REPO_ID_MAX];
    long r = get_id(p, a[0], id);
    if (r) return r;
    int err = pkg_source(id, repo);
    if (!err && copy_to_user(p, a[1], repo, sizeof(repo))) return -C3_EFAULT;
    return -err;
}
SYSCALL(C3_pkg_source, PERM_SYSTEM, sys_pkg_source);

static long sys_pkg_install_repo(struct proc *p, const uint64_t *a)
{
    char id[PKG_REPO_ID_MAX], app[PKG_ID_MAX];
    PATH_BUF(abs);
    if (!abs) return -(long)PKG_E_NOMEM;
    struct pkg_info info;
    long r = user_path(p, a[0], abs, PERM_ACC_READ, PATH_AS_WRITTEN);
    if (r) return r == -C3_EFAULT || r == -C3_EACCES ? r : -(long)PKG_E_IO;
    if ((r = repo_id(p, a[1], id)) != 0 || (r = get_id(p, a[2], app)) != 0) return r;
    memset(&info, 0, sizeof(info));
    int err = pkg_install_repo(abs, id, app, &info);
    if (a[3] && copy_to_user(p, a[3], &info, sizeof(info))) return -C3_EFAULT;
    return -err;
}
SYSCALL(C3_pkg_install_repo, PERM_SYSTEM, sys_pkg_install_repo);

static long progress_call(struct proc *p, const uint64_t *a, bool abi10)
{
    struct pkg_progress pr;
    uint8_t *icon = a[1] ? kmalloc(APPICON_BYTES) : NULL;
    if (a[1] && !icon) return -(long)PKG_E_NOMEM;
    long r = 0;
    pkg_progress(&pr, icon);
    if (icon && pr.state == PKG_JOB_DONE && pr.info.icon && !icon_fits(icon, abi10)) pr.info.icon = 0;
    if (copy_to_user(p, a[0], &pr, sizeof(pr))) r = -C3_EFAULT;
    if (!r && icon && pr.state == PKG_JOB_DONE && pr.info.icon && copy_to_user(p, a[1], icon, appicon_length(icon))) r = -C3_EFAULT;
    kfree(icon);
    return r;
}
static long sys_pkg_progress(struct proc *p, const uint64_t *a) { return progress_call(p, a, false); }
static long sys_pkg_progress_abi10(struct proc *p, const uint64_t *a) { return progress_call(p, a, true); }
SYSCALL(C3_pkg_progress, PERM_SYSTEM, sys_pkg_progress);
SYSCALL(C3_pkg_progress_abi10, PERM_SYSTEM, sys_pkg_progress_abi10);

static long icon_call(struct proc *p, const uint64_t *a, bool abi10)
{
    char id[PKG_ID_MAX];
    long r = get_id(p, a[0], id);
    if (r) return r;
    if (!may_see(p, id)) return -(long)PKG_E_NOTFOUND;
    uint8_t *icon = kmalloc(APPICON_BYTES);
    if (!icon) return -(long)PKG_E_NOMEM;
    int err = pkg_icon(id, icon);
    if (!err && !icon_fits(icon, abi10)) err = PKG_E_NOTFOUND;
    if (!err && copy_to_user(p, a[1], icon, appicon_length(icon))) r = -C3_EFAULT;
    kfree(icon);
    return r ? r : -err;
}
static long sys_pkg_icon(struct proc *p, const uint64_t *a) { return icon_call(p, a, false); }
static long sys_pkg_icon_abi10(struct proc *p, const uint64_t *a) { return icon_call(p, a, true); }
SYSCALL(C3_pkg_icon, PERM_NONE, sys_pkg_icon);
SYSCALL(C3_pkg_icon_abi10, PERM_NONE, sys_pkg_icon_abi10);

static long sys_pkg_remove(struct proc *p, const uint64_t *a)
{
    char id[PKG_ID_MAX];
    if (a[1] & ~(uint64_t)PKG_F_PURGE) return -C3_EINVAL;
    long r = get_id(p, a[0], id);
    return r ? r : -(long)pkg_remove(id, (unsigned)a[1]);
}
SYSCALL(C3_pkg_remove, PERM_SYSTEM, sys_pkg_remove);
