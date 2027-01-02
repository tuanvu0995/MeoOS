/* dnd_grant.c - what drag and drop gives a sandboxed app, and takes from one (gui/dnd.h, "hooks of the
 * sandbox"; docs/security/sandbox-design.md, "Files that are dragged"): the check of the files a sandboxed source offers,
 * and the read-only descriptor a sandboxed target gets. gui/dnd.c decides when either may be asked (the drag,
 * the token of the drop, the lock screen); nothing here is stored or remembered.
 *
 * A path is used only as it was checked: it has no link, "." or "..", the file system follows no link by itself,
 * and the file that is opened has to be the one that was looked at. */
#include "../gui/dnd.h"
#include "proc.h"
#include "pathbuf.h"
#include "c3os_syscall.h"
#include "vfs.h"

/* Is `path` a regular file, named the way the file system names it? *ino: which file */
static bool regular_file(const char *path, uint64_t *ino)
{
    PATH_BUF(abs);
    struct vfs_resolved res;
    struct vstat st;
    return abs && !vfs_realpath("/", path, VFS_FOLLOW_LAST | VFS_NO_LINKS, NULL, abs, &res) && !strcmp(abs, path) &&
           !vfs_stat_ino(path, &st, ino) && st.type == VT_FILE;
}

bool dnd_offer_ok(const char *paths, uint32_t bytes, uint32_t ops, struct dnd_source *from)
{
    const struct proc *p = proc_current();
    if (!p || p->is_system || p->restrict_level || p->deny || p->helper) return false;
    int ref = perm_windows_ref(p);
    if (ref < 0) return false;
    /* A move takes the file away from where it is: only of a file the app may change itself */
    int access = PERM_ACC_READ | (ops & WIN_DRAG_OP_MOVE ? PERM_ACC_WRITE : 0);
    for (uint32_t at = 0; at < bytes; at += (uint32_t)strlen(paths + at) + 1) {
        const char *path = paths + at;
        uint64_t ino;
        if (!regular_file(path, &ino) || perm_drop_closed(p, path) ||
            !perm_app_path_granted(ref, p->app_id, current_task->uid, path, access))
            return false;
    }
    from->sandboxed = true;
    from->app_ref = ref;
    strlcpy(from->app_id, p->app_id, sizeof(from->app_id));
    return true;
}

int dnd_file_open(const struct dnd_source *source, const char *path)
{
    struct proc *p = proc_current();
    if (!p || p->is_system || p->restrict_level || p->deny || p->helper || current_task->uid != source->uid)
        return -C3_EPERM;
    uint64_t ino, opened;
    if (!regular_file(path, &ino) || perm_drop_closed(p, path)) return -C3_EACCES;
    if (source->sandboxed && !perm_app_path_granted(source->app_ref, source->app_id, source->uid, path, PERM_ACC_READ))
        return -C3_EACCES;                                  /* asked again: it may have lost the right since */
    int kfd = vfs_open(path, VO_READ);                      /* as the source's user, so with its file rights */
    if (kfd < 0) return kfd;
    struct vstat st;
    void *dev;
    if (vfs_fstat_ino(kfd, &st, &opened) || st.type != VT_FILE || opened != ino || vfs_devfile(kfd, &dev)) {
        vfs_close(kfd);                                     /* not the file that was checked */
        return -C3_EACCES;
    }
    return (int)proc_fd_install_readonly(p, kfd);
}
