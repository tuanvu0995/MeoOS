/* rp_resolve(): see realpath.h */
#include "realpath.h"

struct walk {
    const struct rp_ops *ops;
    char *out;                          /* resolved so far; "" stands for "/" */
    size_t len;
};

static const char *named(const struct walk *w) { return w->len ? w->out : "/"; }

static void up(struct walk *w)
{
    while (w->len && w->out[w->len - 1] != '/') w->len--;
    if (w->len) w->len--;
    w->out[w->len] = 0;
}

static int add(struct walk *w, const char *name, size_t n)
{
    if (n >= VNAME_MAX || w->len + 1 + n >= VPATH_MAX) return VE_NAMETOOLONG;
    w->out[w->len++] = '/';
    memcpy(w->out + w->len, name, n);
    w->len += n;
    w->out[w->len] = 0;
    return 0;
}

/* The names of `rest` after what is resolved, "." and ".." taken as text: for the permission check of a path
 * that could not be walked to its end. What does not fit is left out. */
static void append_text(struct walk *w, const char *rest)
{
    while (*rest) {
        while (*rest == '/') rest++;
        size_t n = strcspn(rest, "/");
        if (!n) break;
        if (n == 2 && !strncmp(rest, "..", 2)) up(w);
        else if (!(n == 1 && *rest == '.') && add(w, rest, n)) break;
        rest += n;
    }
}

/* What is resolved so far must be a directory that the caller may search */
static int search(const struct walk *w)
{
    struct rp_node node;
    if (w->ops->virtual_tree(w->ops->ctx, named(w))) return 0;
    int r = w->ops->stat(w->ops->ctx, named(w), &node);
    if (r) return r;
    if (node.type != VT_DIR) return VE_NOTDIR;
    return w->ops->may_search(w->ops->ctx, &node) ? 0 : VE_ACCES;
}

/* In a sticky directory that others may write (/tmp), a link is followed only if it belongs to who follows it
 * or to the directory's owner: no user can send another one somewhere with a link put there. */
static int may_follow(const struct walk *w, const struct rp_node *link)
{
    struct rp_node dir;
    char *slash = strrchr(w->out, '/');
    *slash = 0;                         /* the directory of the link, for one call */
    int r = w->ops->stat(w->ops->ctx, *w->out ? w->out : "/", &dir);
    *slash = '/';
    if (r) return r;
    bool open_dir = (dir.mode & 01000) && (dir.mode & 002);
    return !open_dir || link->uid == w->ops->uid || link->uid == dir.uid ? 0 : VE_ACCES;
}

bool vfs_dot_name(const char *path)
{
    size_t n = strlen(path);
    while (n && path[n - 1] == '/') n--;
    size_t start = n;
    while (start && path[start - 1] != '/') start--;
    size_t len = n - start;
    return (len == 1 || len == 2) && !strncmp(path + start, "..", len);
}

bool rp_plain(const char *cwd, const char *path, char *out, bool *want_dir)
{
    struct walk w = { NULL, out, 0 };
    size_t n = strlen(path);
    out[0] = 0;
    if (!n || n >= VPATH_MAX) return false;
    *want_dir = path[n - 1] == '/';
    const char *parts[] = { path[0] == '/' ? "" : cwd, path };
    for (int i = 0; i < 2; i++) {
        for (const char *p = parts[i]; *p; p += n) {
            while (*p == '/') p++;
            n = strcspn(p, "/");
            if (!n) break;
            if ((n == 1 && p[0] == '.') || (n == 2 && !strncmp(p, "..", 2)) || add(&w, p, n)) return false;
        }
    }
    if (!w.len) { out[0] = '/'; out[1] = 0; }
    return true;
}

int rp_resolve(const struct rp_ops *ops, const char *cwd, const char *path, unsigned flags,
               const struct vfs_closed *closed, struct rp_work *work, char *out, struct vfs_resolved *res)
{
    struct walk w = { ops, out, 0 };
    size_t from_cwd = 0;                /* leading bytes of `pending` that must not turn out to be links */
    unsigned links = 0;
    out[0] = 0;
    *res = (struct vfs_resolved){ 0, false };
    size_t n = strlen(path);
    if (!n) return VE_NOENT;
    if (n >= VPATH_MAX) return VE_NAMETOOLONG;
    bool want_dir = path[n - 1] == '/' || (flags & VFS_WANT_DIR);
    if (path[0] == '/') {
        memcpy(work->pending, path, n + 1);
    } else {
        from_cwd = strlen(cwd);
        if (from_cwd >= VPATH_MAX) return VE_NAMETOOLONG;
        memcpy(work->pending, cwd, from_cwd);
        work->pending[from_cwd] = '/';
        memcpy(work->pending + from_cwd + 1, path, n + 1);
    }

    const char *p = work->pending;
    int r = 0;
    for (;;) {
        while (*p == '/') p++;
        if (!*p) break;
        n = strcspn(p, "/");
        const char *after = p + n;
        while (*after == '/') after++;
        bool last = !*after;
        r = search(&w);
        if (r) goto unresolved;
        if (n == 1 && p[0] == '.') { p += n; continue; }
        if (n == 2 && !strncmp(p, "..", 2)) { up(&w); p += n; continue; }
        size_t before = w.len;
        r = add(&w, p, n);
        if (r) goto unresolved;
        if (ops->virtual_tree(ops->ctx, out)) { p += n; continue; }
        struct rp_node node;
        r = ops->stat(ops->ctx, out, &node);
        if (r == VE_NOENT && last && (flags & VFS_MISSING_LAST_OK) && !want_dir) { r = 0; break; }
        if (r) { res->resolved = (uint16_t)before; append_text(&w, p + n); goto failed; }
        if (node.type != VT_LINK || (last && !(flags & VFS_FOLLOW_LAST) && !want_dir)) { p += n; continue; }

        /* a link to follow */
        if ((size_t)(p - work->pending) < from_cwd) r = VE_NOTDIR;     /* replaced by a link since chdir */
        else if (flags & VFS_NO_LINKS) r = VE_LOOP;                    /* before anything of the link is read */
        else if (closed && closed->closed(closed->ctx, out)) { res->closed_link = true; r = VE_ACCES; }
        else if (++links > VFS_LINKS_MAX) r = VE_LOOP;
        else r = may_follow(&w, &node);
        int k = r ? 0 : ops->readlink(ops->ctx, out, work->target, sizeof(work->target));
        if (!r && k <= 0) r = k ? k : VE_NOENT;
        size_t rest = strlen(p + n);
        if (!r && (size_t)k + rest >= sizeof(work->joined)) r = VE_NAMETOOLONG;
        if (r) { res->resolved = (uint16_t)before; append_text(&w, p + n); goto failed; }
        if (!rest && work->target[k - 1] == '/') want_dir = true;
        memcpy(work->joined, work->target, (size_t)k);
        memcpy(work->joined + k, p + n, rest + 1);
        memcpy(work->pending, work->joined, (size_t)k + rest + 1);
        if (work->pending[0] == '/') { w.len = 0; out[0] = 0; }
        else up(&w);
        p = work->pending;
        from_cwd = 0;
    }
    if (!r && want_dir && !ops->virtual_tree(ops->ctx, named(&w))) {
        struct rp_node node;
        r = ops->stat(ops->ctx, named(&w), &node);
        if (!r && node.type != VT_DIR) r = VE_NOTDIR;
    }
    res->resolved = (uint16_t)w.len;
    goto done;

unresolved:                             /* the name at p was not looked up */
    res->resolved = (uint16_t)w.len;
    append_text(&w, p);
failed:
done:
    if (!w.len) { out[0] = '/'; out[1] = 0; if (!r) res->resolved = 1; }
    return r;
}
