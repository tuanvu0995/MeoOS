/* The alarm table as seen by processes: system calls 0x1080-0x1083 (include/alarm.h, docs/system/alarms.md).
 *
 * The entries a process reaches are those of its own app and user. App id, origin and user come from the
 * kernel's record of the caller (proc->app_id, is_system and exe, set by the loader from where the program
 * was loaded, and the uid of its task), never from an argument. User memory is touched only through the copy helpers; the work itself is done by
 * the init task (kernel/alarm.c), so these handlers only copy in, ask and copy out. */
#include "proc.h"
#include "c3os_syscall.h"
#include "alarm.h"
#include "shell.h"
#include "sandbox.h"
#include "pathbuf.h"

/* Where the calling program comes from, by the loader's rule (set_identity in proc/exec.c): the system image;
 * a program of /data/apps/<id>/ (or a helper), whose id is then <id>; or any other file, whose id is derived from its path.
 * Together with the id this is the owner of an alarm, so a package can never reach the entries of a system
 * program with the same id, or the other way round. */
static int origin_of(const struct proc *p)
{
    if (p->is_system) return ALARM_FROM_SYSTEM;
    PATH_BUF(path);
    if (!path) return ALARM_FROM_FILE;          /* the answer that gives the least */
    ksnprintf(path, VPATH_MAX, "/data/apps/%s/", p->app_id);
    /* a helper is its app, also one of a library, whose file lies in the library's folder */
    return p->helper || !strncmp(path, p->exe, strlen(path)) ? ALARM_FROM_PACKAGE : ALARM_FROM_FILE;
}

/* Does a program with this id and origin exist now? (the weak default is in kernel/alarm.c) A system id is
 * a program of the system image or a shell command (the alarm command keeps its entries under "alarm"); a
 * package is its installed file, and only as long as no system program has taken the id, which is when the
 * loader would stop giving that file the id. Called by the init task. */
int alarm_program_exists(const char *app_id, int origin)
{
    struct vstat st;
    if (origin == ALARM_FROM_SYSTEM) return sysimg_find(app_id) || shell_find_cmd(app_id) ? 1 : 0;
    if (origin != ALARM_FROM_PACKAGE) return 1;         /* a file's id comes from its path: nothing to compare */
    if (sysimg_find(app_id)) return 0;
    PATH_BUF(path);
    if (!path) return -1;                               /* not known */
    ksnprintf(path, VPATH_MAX, "/data/apps/%s/app.elf", app_id);
    int r = vfs_stat(path, &st);
    if (r == 0) return st.type == VT_FILE ? 1 : 0;
    return r == VE_NOENT ? 0 : -1;                      /* an I/O error is not "removed" */
}

/* Called by the init task. A package needs the permission as for C3_notify_post; an undecided one counts as
 * no. A program file is known to the sandbox while it runs or has an answer, so without one it shows nothing. */
bool alarm_may_notify(const char *app_id, int origin, int uid)
{
    return origin == ALARM_FROM_SYSTEM || sbx_query(app_id, uid, SBX_NOTIFY) == SBX_ALLOW;
}

/* A key argument: 0, -EFAULT for a bad pointer, -EINVAL if it is longer than a key can be */
static long key_in(struct proc *p, uint64_t uaddr, char key[ALARM_KEY_MAX])
{
    long r = strncpy_from_user(p, key, uaddr, ALARM_KEY_MAX);
    return r >= 0 ? 0 : r == -C3_EFAULT ? r : -C3_EINVAL;
}

static long sys_alarm_set(struct proc *p, const uint64_t *a)
{
    struct alarm al;
    if (copy_from_user(p, &al, a[0], sizeof(al))) return -C3_EFAULT;
    /* The first-use question, while the app has a window to ask from: the alarm itself is posted later, when
     * it may have none. The answer does not decide whether the alarm is set. */
    if (!p->is_system) sbx_ask(SBX_NOTIFY);
    return alarm_set_as(p->app_id, origin_of(p), current_task->uid, &al);
}
SYSCALL(C3_alarm_set, PERM_NONE, sys_alarm_set);

static long sys_alarm_cancel(struct proc *p, const uint64_t *a)
{
    char key[ALARM_KEY_MAX];
    long r = key_in(p, a[0], key);
    return r ? r : alarm_cancel_as(p->app_id, origin_of(p), current_task->uid, key);
}
SYSCALL(C3_alarm_cancel, PERM_NONE, sys_alarm_cancel);

static long sys_alarm_list(struct proc *p, const uint64_t *a)
{
    struct alarm out[ALARM_PER_APP];        /* 3 KB of the 16 KB kernel stack of a process */
    int max = a[1] < ALARM_PER_APP ? (int)a[1] : ALARM_PER_APP;
    int n = alarm_list_as(p->app_id, origin_of(p), current_task->uid, out, max);
    if (n > 0 && copy_to_user(p, a[0], out, (size_t)n * sizeof(out[0]))) return -C3_EFAULT;
    return n;
}
SYSCALL(C3_alarm_list, PERM_NONE, sys_alarm_list);

static long sys_alarm_dismiss(struct proc *p, const uint64_t *a)
{
    char key[ALARM_KEY_MAX];
    long r = key_in(p, a[0], key);
    return r ? r : alarm_dismiss_as(p->app_id, origin_of(p), current_task->uid, key, a[1] != 0);
}
SYSCALL(C3_alarm_dismiss, PERM_NONE, sys_alarm_dismiss);
