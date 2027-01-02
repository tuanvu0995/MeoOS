/* The walk behind vfs_realpath() (vfs.h): turns a path into one that contains no symbolic link, asking its
 * caller about every entry. It has no state, no lock and no memory of its own, so the host test
 * tests/host/test_realpath.c runs it on a table of files. Private to fs/.
 *
 * The rules are docs/system/links-design.md section 3. */
#pragma once
#include "vfs.h"

struct rp_node {
    uint8_t  type;                      /* VT_FILE, VT_DIR, VT_DEV or VT_LINK */
    uint16_t uid, gid, mode;
};

/* All paths given to the functions are absolute, normalised and hold no link before their last name. */
struct rp_ops {
    int  (*stat)(void *ctx, const char *abs, struct rp_node *out);      /* the entry itself; 0 or VE_* */
    /* The target of a link, ended with 0: its length, VE_NAMETOOLONG if it does not fit, or another VE_* */
    int  (*readlink)(void *ctx, const char *abs, char *buf, size_t cap);
    bool (*may_search)(void *ctx, const struct rp_node *dir);
    bool (*virtual_tree)(void *ctx, const char *abs);   /* /proc, /dev and /bin: no links, no entries to ask about */
    uint16_t uid;                       /* of who is asking, for the rule of sticky directories */
    void *ctx;
};

/* Work memory of one walk: from the heap, not the stack */
struct rp_work {
    char pending[2 * VPATH_MAX];        /* what is left to walk: the working directory and the path at first */
    char joined[VPATH_MAX];             /* a target and what followed the link */
    char target[VPATH_MAX];
};

/* The path as text, absolute, with single slashes, in out (VPATH_MAX bytes): false when it has a "." or ".."
 * name or does not fit, which only the walk can answer. When the driver finds an entry under this text and the
 * entry is no link, the path holds no link at all (a driver walks through directories only): it is then what
 * rp_resolve() would give, for one lookup instead of two per name. *want_dir: the path ends in "/". */
bool rp_plain(const char *cwd, const char *path, char *out, bool *want_dir);

int rp_resolve(const struct rp_ops *ops, const char *cwd, const char *path, unsigned flags,
               const struct vfs_closed *closed, struct rp_work *work, char *out, struct vfs_resolved *res);
