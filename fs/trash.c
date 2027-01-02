/* Trash: move an item into the trash of its volume, <home>/.trash or <mount point>/.Trash-<uid> (docs/system/trash.md,
 * "Putting an item in").
 *
 * Who calls: the C3_trash system call (proc/sys_trash.c) after the sandbox has checked the item's path, and
 * kernel code through vfs_trash(). The rights of the calling task decide whether the item may be moved;
 * everything written into the trash folder is written as the kernel, so an app needs no access to it.
 *
 * Locking: the name choice, the exclusive create of the info file and the rename happen under one hold of
 * the VFS lock (fs/vfs_locked.h), so two callers never get the same name and nothing is replaced.
 *
 * Limits: the item's user must have a home directory, also for an item of another volume. */
#include "trash.h"
#include "pathbuf.h"
#include "trashinfo.h"
#include "vfs_locked.h"
#include "clock.h"
#include "users.h"

#define TRASH_INFO_MODE 0600

/* Work space. Used only while the VFS lock is held, and static because a process's kernel stack (16 KB)
 * should not carry four path buffers and an info text once paths grow. */
static struct {
    char dir[VPATH_MAX];                    /* <trash>, then <trash>/files or <trash>/info while they are made */
    char item[VPATH_MAX];                   /* <trash>/files/<stored> */
    char info[VPATH_MAX];                   /* <trash>/info/<stored>.trashinfo */
    char stored[VNAME_MAX];
    char mount[VPATH_MAX];                  /* the volume of the item */
    char home_mount[VPATH_MAX];             /* the volume of the home directory */
    char text[3 * VPATH_MAX + 64];          /* every path byte escaped, and the fixed lines */
} w;

/* Only "no space" is told apart when the trash folder cannot be used: the caller offers the same either way. */
static int trash_error(int r) { return !r || r == VE_NOSPC ? r : VE_ROFS; }

/* The directory exists, is a directory, belongs to the user and is closed to everyone else. A missing one is
 * created; one of the user's own with other permission bits (made by hand, or by an older system) gets them
 * set back, so that what goes in is never readable by others. */
static int own_dir(const char *abs, const struct user *u)
{
    struct vstat st;
    int r = vfsl_stat(abs, &st);
    if (r == VE_NOENT) r = vfsl_mkdir(abs, u->uid, u->gid, TRASH_DIR_MODE);
    else if (!r && (st.type != VT_DIR || st.uid != u->uid)) r = VE_ROFS;
    else if (!r && st.mode != TRASH_DIR_MODE) r = vfsl_chmod(abs, TRASH_DIR_MODE);
    return trash_error(r);
}

/* Absolute, normalized, and not "/": what /etc/passwd should hold as a home directory. */
static bool clean_dir(const char *p)
{
    if (p[0] != '/' || !p[1]) return false;
    for (; *p; p++) {
        if (p[0] != '/') continue;
        if (!p[1] || p[1] == '/') return false;
        if (p[1] == '.' && (!p[2] || p[2] == '/' || (p[2] == '.' && (!p[3] || p[3] == '/')))) return false;
    }
    return true;
}

/* Steps 5 to 9 of docs/system/trash.md. Call with the VFS lock held. */
static int put_locked(const char *abs, const char *mount, bool home_volume, const struct user *u,
                      const struct datetime *when)
{
    static const char *const subdirs[] = { TRASH_FILES_DIR, TRASH_INFO_DIR };
    struct vstat st;
    int dl = trash_dir(mount, u->home, home_volume, u->uid, w.dir, sizeof(w.dir));
    /* the longest path made below is <trash>/info/<stored>.trashinfo */
    size_t fixed = (size_t)(dl < 0 ? 0 : dl) + 1 + strlen(TRASH_INFO_DIR) + 1 + strlen(TRASH_INFO_SUFFIX);
    size_t name_max = VNAME_MAX - 1 - strlen(TRASH_INFO_SUFFIX);
    if (dl < 0 || fixed + TRASH_NAME_MIN > VPATH_MAX - 1) return VE_ROFS;
    if (name_max > VPATH_MAX - 1 - fixed) name_max = VPATH_MAX - 1 - fixed;

    int tl = trash_info_text(trash_recorded_path(abs, mount, home_volume), when, w.text, sizeof(w.text));
    if (tl < 0) return VE_NAMETOOLONG;

    int r = own_dir(w.dir, u);
    for (unsigned i = 0; !r && i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {
        ksnprintf(w.item, sizeof(w.item), "%s/%s", w.dir, subdirs[i]);
        r = own_dir(w.item, u);
    }
    if (r) return r;

    const char *name = strrchr(abs, '/') + 1;
    for (int attempt = 1; attempt <= TRASH_NAME_TRIES; attempt++) {
        if (trash_stored_name(name, attempt, name_max, w.stored, sizeof(w.stored)) < 0) return VE_NAMETOOLONG;
        ksnprintf(w.item, sizeof(w.item), "%s/" TRASH_FILES_DIR "/%s", w.dir, w.stored);
        ksnprintf(w.info, sizeof(w.info), "%s/" TRASH_INFO_DIR "/%s" TRASH_INFO_SUFFIX, w.dir, w.stored);
        r = vfsl_stat(w.item, &st);
        if (!r) continue;                           /* an item has this name, with or without an info file */
        if (r != VE_NOENT) return VE_ROFS;
        r = vfsl_create(w.info, w.text, (uint32_t)tl, u->uid, u->gid, TRASH_INFO_MODE);
        if (r == VE_EXIST) continue;                /* an info file has it */
        if (r) return trash_error(r);
        /* The info file is on the disk and reserves the name; nothing is at w.item, so nothing is replaced. */
        r = vfsl_rename(abs, w.item);
        if (r) vfsl_remove(w.info);
        return r;
    }
    return VE_EXIST;
}

int trash_put(char *abs)
{
    struct user u;
    struct datetime when;
    if (!vfsl_on_disk(abs)) return VE_ACCES;        /* /proc, /dev, /bin: nothing there can be moved */
    /* Read before the lock is taken: both read files through the VFS. */
    bool has_home = user_by_uid(current_task->uid, &u) == 0 && clean_dir(u.home);
    uint32_t now = time_now();
    time_to_date(now ? time_local(now) : 0, &when); /* clock not set: 1970, which readers take as "age unknown" */

    vfs_lock();
    vfsl_mount_point(abs, w.mount);
    int r = 0;
    bool home_volume = true;
    if (has_home) {
        vfsl_mount_point(u.home, w.home_mount);
        home_volume = !strcmp(w.mount, w.home_mount);
        if (trash_refused(abs, w.mount, u.home)) r = VE_ACCES;
    }
    if (!r) r = vfsl_may_move(abs);                 /* also VE_NOENT when the item is not there */
    if (!r && !has_home) r = VE_ROFS;
    if (!r) r = put_locked(abs, w.mount, home_volume, &u, &when);
    vfs_unlock();
    return r;
}

int vfs_trash(const char *path)
{
    if (vfs_dot_name(path)) return VE_INVAL;
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    int r = vfs_resolve(path, abs);
    return r ? r : trash_put(abs);
}
