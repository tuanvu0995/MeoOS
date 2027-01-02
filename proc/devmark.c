/* The developer mark (docs/security/developer-mark.md): who holds it and what it may start. */
#include "proc.h"
#include "devmark.h"
#include "pathbuf.h"
#include "users.h"
void task_developer_session(void)
{
    struct task *t = current_task;
    t->dev_uid = t->uid && perm_developer_enabled(t->uid) ? t->uid : 0;
}

uint16_t devmark_candidate(void)
{
    const struct task *home = task_home(current_task);
    if (home->proc) return proc_is_developer(home->proc) ? current_task->uid : 0;
    return current_task->dev_uid == current_task->uid ? current_task->dev_uid : 0;
}

bool task_developer(void) { return devmark_candidate() != 0; }

/* The place of the resolved path abs for that user */
static int place_of(const char *abs, uint16_t uid)
{
    struct user u;
    return devmark_place(abs, user_by_uid(uid, &u) ? "" : u.home);
}

/* root's alone: the opened file, and every folder above it */
static bool roots_only(int fd, const char *abs)
{
    struct vstat st;
    return !vfs_fstat(fd, &st) && st.type == VT_FILE && code_trusted_file(&st) && proc_folders_trusted(abs);
}

/* In the Developer folder a program is the user's own or root's: what another user owns there is not theirs to
 * run with the mark. The folders above it need no check, they cannot change what such a file holds. */
static bool users_or_roots(int fd, uint16_t uid)
{
    struct vstat st;
    return !vfs_fstat(fd, &st) && st.type == VT_FILE && (!st.uid || st.uid == uid);
}

/* Where the file that was opened is now. It was opened without following a link, so this is where it lies. */
bool devmark_file(int fd, uint16_t uid)
{
    PATH_BUF(abs);
    if (!abs || vfs_path(fd, abs)) return false;
    int place = place_of(abs, uid);
    return (place == DEV_PLACE_HOME && users_or_roots(fd, uid)) || (place == DEV_PLACE_ROOT && roots_only(fd, abs));
}

bool devmark_linker(int fd, const char *abs, uint16_t uid)
{
    return devmark_file(fd, uid) || roots_only(fd, abs);
}

/* /bin is not a folder of files here but the names of the shell's commands, which cannot be loaded. A script that
 * names /bin/sh or /bin/bash means the program of that name, which the developer tools put into /usr/bin, so it gets
 * that one, as on a system where the two folders are one. Without such a file the line stays as written. */
void devmark_bin_interpreter(char *interp)
{
    char usr[SHEBANG_MAX + 4];
    struct vstat st;
    if (strncmp(interp, "/bin/", 5)) return;
    ksnprintf(usr, sizeof(usr), "/usr%s", interp);
    if (strlen(usr) < SHEBANG_MAX && vfs_stat(usr, &st) == 0 && st.type == VT_FILE) strlcpy(interp, usr, SHEBANG_MAX);
}

/* abs may be run, is in a developer place, and a script's interpreter is too (depth: it has to be a program) */
static long startable(const char *abs, uint16_t uid, int depth)
{
    if (devmark_under_system(abs)) return -C3_EACCES;
    long r = proc_may_execute(abs);
    if (r) return r;
    int fd = vfs_open(abs, VO_READ);            /* follows no link */
    if (fd < 0) return fd;
    char head[SHEBANG_MAX], interp[SHEBANG_MAX], arg[SHEBANG_MAX];
    int n = vfs_read(fd, head, sizeof(head));
    bool placed = devmark_file(fd, uid);
    vfs_close(fd);
    if (!placed) return -C3_EACCES;
    int script = shebang_parse(head, n < 0 ? 0 : (size_t)n, interp, arg);
    if (script == 1) return 0;
    if (script || depth) return -C3_ENOEXEC;
    PATH_BUF(real);
    if (!real) return -C3_ENOMEM;
    struct vfs_resolved res;
    devmark_bin_interpreter(interp);            /* the same program the loader takes */
    if ((r = vfs_realpath("/", interp, VFS_FOLLOW_LAST, NULL, real, &res))) return r;
    return startable(real, uid, depth + 1);
}

long devmark_may_start(const struct proc *p, const char *abs)
{
    uint16_t uid = current_task->uid;
    if (!uid || !perm_developer_enabled(uid)) return -C3_EACCES;           /* asked at every start */
    return startable(abs, uid, 0);
}

bool devmark_decide(const struct proc *p, int fd)
{
    return p->developer && p->uid && !p->restrict_level && !p->deny && !p->helper && fd >= 0 &&
           perm_developer_enabled(p->uid) && devmark_file(fd, p->uid);
}
