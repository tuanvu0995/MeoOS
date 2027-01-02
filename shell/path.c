/* Paths as the shell's commands take them. The commands are part of the kernel and call the VFS, which neither
 * follows a symbolic link nor knows what ".." means behind one; these resolve a path as a system call of a
 * program does (docs/system/links-design.md, section 7). Only "cd" works on the text first. */
#include "cmdio.h"
#include "proc.h"
#include "pathbuf.h"

int sh_path(const char *path, bool follow, char *out)
{
    struct vfs_resolved res;
    unsigned flags = VFS_MISSING_LAST_OK | (follow ? VFS_FOLLOW_LAST : 0);
    return vfs_realpath(current_task->cwd, path, flags, NULL, out, &res);
}

int sh_path_own(const char *path, char *out)
{
    size_t n = strlen(path);
    if (vfs_dot_name(path)) return VE_INVAL;
    if (n > 1 && path[n - 1] == '/') {
        /* "link/" means the folder behind the link: what removes or moves a name must not reach it */
        PATH_BUF(bare);
        if (!bare) return VE_NOMEM;
        struct vstat st;
        if (strlcpy(bare, path, VPATH_MAX) >= VPATH_MAX) return VE_NAMETOOLONG;
        while (n > 1 && bare[n - 1] == '/') bare[--n] = 0;
        if (!sh_lstat(bare, &st) && st.type == VT_LINK) return VE_NOTDIR;
    }
    return sh_path(path, false, out);
}

int sh_stat(const char *path, struct vstat *st)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    int r = sh_path(path, true, abs);
    return r ? r : vfs_stat(abs, st);
}

int sh_lstat(const char *path, struct vstat *st)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    int r = sh_path(path, false, abs);
    return r ? r : vfs_stat(abs, st);
}

int sh_open(const char *path, int flags)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    /* with VO_EXCL a link is a name that is taken */
    int r = sh_path(path, !(flags & VO_EXCL), abs);
    return r ? r : vfs_open(abs, flags);
}

int sh_opendir(const char *path)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    int r = sh_path(path, true, abs);
    return r ? r : vfs_opendir(abs);
}
