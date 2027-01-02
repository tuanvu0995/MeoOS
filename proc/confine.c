/* C3_sbx_confine: a system program that is about to read what strangers send gives up everything but its
 * sockets and the files below a few folders, as one ordinary account (docs/security/sandbox-design.md, "The server
 * level"). For good: there is no call that widens or lifts it. The calls left are in restrict.c; the paths are
 * checked by confine_allows() from every path check of proc/syscall.c, where the file system follows no
 * symbolic link for such a process, so a name below a folder cannot lead out of it. */
#include "proc.h"
#include "confine.h"
#include "memfd.h"
#include "users.h"
#include "vfs.h"

struct confine {
    int count;
    struct { char path[VPATH_MAX]; bool write; } root[C3_CONFINE_ROOTS];
};

/* abs below (or at) root: the rest of it after the root, or NULL */
static const char *below(const char *abs, const char *root)
{
    size_t n = strlen(root);
    if (strncmp(abs, root, n) || (abs[n] && abs[n] != '/')) return NULL;
    return abs + n;
}

static int root_of(const struct confine *c, const char *abs, bool write)
{
    for (int i = 0; c && i < c->count; i++) {
        const char *rest = below(abs, c->root[i].path);
        if (!rest) continue;
        bool hidden = false;                            /* no name that starts with a dot, "." and ".." included */
        for (const char *s = rest; *s; s++) hidden |= s[0] == '/' && s[1] == '.';
        if (hidden) continue;
        if (write && (!c->root[i].write || !*rest)) continue;       /* the folder itself stays */
        return i;
    }
    return -1;
}

bool confine_allows(const struct proc *p, const char *abs, bool write) { return root_of(p->confine, abs, write) >= 0; }

bool confine_same_root(const struct proc *p, const char *a, const char *b)
{
    int r = root_of(p->confine, a, true);
    return r >= 0 && r == root_of(p->confine, b, true);
}

static bool terminated(const char *s, size_t n)
{
    while (n && *s) s++, n--;
    return n != 0;
}

/* Every folder lies below the home of the account that is taken on: no system folder can be served. None lies in
 * another one, so each path has at most one folder that says whether it may be written. */
static long take_roots(const struct c3_confine *in, struct confine *out)
{
    struct user owner;
    if (user_by_uid(in->uid, &owner)) return -C3_EINVAL;
    if (!in->count || in->count > C3_CONFINE_ROOTS) return -C3_EINVAL;
    out->count = (int)in->count;
    for (int i = 0; i < out->count; i++) {
        char abs[VPATH_MAX];
        struct vfs_resolved res;
        struct vstat st;
        if (in->root[i].path[0] != '/' || !terminated(in->root[i].path, VPATH_MAX)) return -C3_EINVAL;
        /* a folder as it is written: no link in it, no ".." */
        if (vfs_realpath("/", in->root[i].path, VFS_NO_LINKS, NULL, abs, &res) || strcmp(abs, in->root[i].path) ||
            vfs_stat(abs, &st) || st.type != VT_DIR) return -C3_EINVAL;
        const char *rest = below(abs, owner.home);
        if (!rest || !*rest) return -C3_EINVAL;
        for (int j = 0; j < i; j++)
            if (below(abs, out->root[j].path) || below(out->root[j].path, abs)) return -C3_EINVAL;
        strlcpy(out->root[i].path, abs, sizeof(out->root[i].path));
        out->root[i].write = in->root[i].write != 0;
    }
    return 0;
}

static long sys_sbx_confine(struct proc *p, const uint64_t *a)
{
    if (!p->is_system || p->restrict_level || p->deny || current_task->uid) return -C3_EPERM;
    /* another thread, or another process on the same memory, could use what is being taken away */
    if (!proc_wait_alone(p) || p->mem->refs > 1) return -C3_EBUSY;
    struct c3_confine *in = kmalloc(sizeof(*in));
    struct confine *c = kmalloc(sizeof(*c));
    long r = -C3_ENOMEM;
    if (in && c) r = copy_from_user(p, in, a[0], sizeof(*in)) ? -C3_EFAULT : !in->uid || !in->gid ? -C3_EINVAL : take_roots(in, c);
    if (!r && (vma_any_wx(p) || memfd_maps_writable(p, false) || !proc_fds_confine(p))) r = -C3_EBUSY;
    if (!r) {
        current_task->uid = p->uid = in->uid;
        current_task->gid = p->gid = in->gid;
        p->confine = c;
        proc_restrict(p, PROC_SERVER);
        c = NULL;
    }
    kfree(in);
    kfree(c);
    return r;
}
SYSCALL(C3_sbx_confine, PERM_NONE, sys_sbx_confine);
