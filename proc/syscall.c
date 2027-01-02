/* System call dispatch and the Linux-compatible calls (numbers and argument layouts of Linux on arm64).
 * MeoOS's own calls are in sys_c3.c. Calls register themselves with SYSCALL() (proc.h).
 *
 * The single place where permissions are enforced is syscall_dispatch() (by class) together with
 * user_path() (by path): a handler never runs for a sandboxed app that lacks the permission. */
#include "proc.h"
#include "pagecache.h"
#include "helper.h"
#include "devfile.h"
#include "poll.h"
#include "memfd.h"
#include "netapi.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "win.h"
#include "abi.h"
#include "pathbuf.h"
#include "sandbox.h"
#ifdef CONFIG_AUDIO
#include "audio.h"
#endif

#define AT_FDCWD (-100)
#define AT_REMOVEDIR 0x200
#define LINUX_MAX 456             /* above the highest Linux number taken: fchmodat2 452 */
#define C3_MAX    512             /* MeoOS's own calls: C3_BASE to C3_BASE + C3_MAX - 1 */

extern const struct sysent __syscalls_start[], __syscalls_end[];
static const struct sysent *linux_tab[LINUX_MAX], *c3_tab[C3_MAX];

void syscall_init(void)
{
    for (const struct sysent *e = __syscalls_start; e < __syscalls_end; e++) {
        const struct sysent **slot = e->nr < LINUX_MAX ? &linux_tab[e->nr] :
            e->nr >= C3_BASE && e->nr < C3_BASE + C3_MAX ? &c3_tab[e->nr - C3_BASE] : NULL;
        if (!slot) continue;
        /* two calls on one number: the one linked later would silently answer for both */
        if (*slot) {
            kprintf("[proc] system call %u is registered twice, halting\n", (unsigned)e->nr);
            __builtin_trap();
        }
        *slot = e;
    }
}

#ifdef C3_TESTS
/* A call that is missing is the first thing to know about a program that does not run: say which, once per
 * program and number */
static void log_missing(const struct proc *p, uint64_t nr)
{
    static struct { uint32_t program, nr; } seen[64];
    static unsigned next;
    uint32_t program = 2166136261u;
    for (const char *c = p->app_id; *c; c++) program = (program ^ (uint8_t)*c) * 16777619u;
    for (unsigned i = 0; i < 64; i++)
        if (seen[i].program == program && seen[i].nr == (uint32_t)nr) return;
    seen[next % 64].program = program;
    seen[next++ % 64].nr = (uint32_t)nr;
    kprintf("[proc] %s: system call %u is not implemented (ENOSYS)\n", p->app_id, (unsigned)nr);
}
#endif

/* trap: 'a' is the trap frame of the calling thread, not only six arguments */
static long dispatch(struct proc *p, uint64_t nr, const uint64_t *a, bool trap)
{
    const struct sysent *e = nr < LINUX_MAX ? linux_tab[nr] : (nr >= C3_BASE && nr < C3_BASE + C3_MAX) ? c3_tab[nr - C3_BASE] : NULL;
    if (!e) {
#ifdef C3_TESTS
        log_missing(p, nr);
#endif
        return -C3_ENOSYS;
    }
    if ((p->restrict_level || p->deny) && !proc_restricted_allows(p, nr, a)) return -C3_EPERM;
    if (!trap && (e->flags & SYSENT_FRAME)) return -C3_EINVAL;     /* it would read what is behind the six */
    /* Without the network (C3_SPAWN_NO_NET): every call that needs the permission, also for a system program. A
     * socket layer that decides by family registers its calls without it and asks proc_no_net() itself */
    if ((p->deny & PROC_NO_NET) && e->perm == PERM_NETWORK) return -C3_EACCES;
    if (e->perm && !p->is_system) {
        int r = perm_check(p, e->perm);
        if (r < 0) return r;
    }
    long r = e->fn(p, a);
    vfs_names_release();                /* a path from a folder descriptor has been used */
    struct uthread *u = uthread_current();
    if (u->held.kind != PFD_FREE) proc_fd_release(p, u);
    return r;
}

long syscall_dispatch(struct proc *p, uint64_t nr, const uint64_t *frame) { return dispatch(p, nr, frame, true); }
long syscall_call(struct proc *p, uint64_t nr, const uint64_t *args) { return dispatch(p, nr, args, false); }

/* May a process without the files right use abs? 0: no. ALLOWED: its codec folder, which the sandbox is not asked
 * about (it is closed to every app there). JUDGE: what came in its own package and its libraries (docs/packages/helpers.md),
 * under the usual rules. */
enum { REFUSED, ALLOWED, JUDGE };
static int without_files(struct proc *p, const char *abs, int access)
{
    if (access != PERM_ACC_READ) return REFUSED;
    if (perm_codec_file(p, abs)) return ALLOWED;
    return helper_own_file(p->app_id, abs) || perm_dependency_file(p, abs) ? JUDGE : REFUSED;
}

/* May p use this resolved path? abs has no "." or ".." left, and the file system follows no symbolic links.
 * May ask the user and wait for the answer. */
static long path_allowed(struct proc *p, const char *abs, int access)
{
    if (p->deny & PROC_NO_FILES) {
        int r = without_files(p, abs, access);
        if (r != JUDGE) return r == ALLOWED ? 0 : -C3_EACCES;
    }
    if (p->restrict_level == PROC_SERVER) return confine_allows(p, abs, access & PERM_ACC_WRITE) ? 0 : -C3_EACCES;
    return p->is_system ? 0 : perm_check_path(p, abs, access);
}

/* path_allowed() without a question to anybody */
static bool path_granted(struct proc *p, const char *abs, int access)
{
    if (p->deny & PROC_NO_FILES) {
        int r = without_files(p, abs, access);
        if (r != JUDGE) return r == ALLOWED;
    }
    if (p->restrict_level == PROC_SERVER) return confine_allows(p, abs, access & PERM_ACC_WRITE);
    return p->is_system || perm_path_granted(p, abs, access);
}

/* The descriptor that "/proc/self/fd/<n>" names, with *rest at what follows the number ("" or "/..."); -1: path is
 * not one of these */
static int fd_of_path(const char *path, const char **rest)
{
    static const char dir[] = "/proc/self/fd/";
    if (strncmp(path, dir, sizeof(dir) - 1)) return -1;
    const char *s = path + sizeof(dir) - 1;
    int fd = 0;
    if (*s < '0' || *s > '9') return -1;
    for (; *s >= '0' && *s <= '9'; s++)
        if ((fd = fd * 10 + (*s - '0')) > 0xFFFF) return -1;
    if (*s && *s != '/') return -1;
    *rest = s;
    return fd;
}

/* Does path go through "/proc/self/exe" or "/proc/self/fd/<n>"? Where it leads depends on the process, not on the
 * text, as a path from a folder descriptor does. */
static bool proc_link(const char *path)
{
    const char *rest;
    return !strcmp(path, "/proc/self/exe") || fd_of_path(path, &rest) >= 0;
}

/* Rewrites such a path to the place of the program's file, or of that file or folder, so every check of a path
 * applies to it as if the program had written it out: a descriptor gives no right here. A folder that is only passed
 * through (PFD_PASS) has nothing taken from it. A call that removes or moves a name (PATH_NAME) must name more than
 * the link itself, which is not its to remove. */
static long follow_proc_link(struct proc *p, char *path, unsigned how)
{
    const char *rest = "";
    int fd = fd_of_path(path, &rest);
    if ((how & PATH_NAME) && !rest[strspn(rest, "/")]) return -C3_EPERM;
    if (fd < 0) {
        strlcpy(path, p->exe, VPATH_MAX);
        return 0;
    }
    const struct pfd *f = proc_fd(p, fd);
    if (!f) return -C3_ENOENT;
    if (f->kind != PFD_FILE && f->kind != PFD_DIR && (f->kind != PFD_PASS || *rest)) return -C3_EACCES;
    PATH_BUF(real);
    if (!real) return -C3_ENOMEM;
    long r = vfs_path((int)(intptr_t)f->obj - 1, real);             /* KFD(), defined below */
    if (r) return r;
    size_t n = strlen(real);
    if (ksnprintf(real + n, VPATH_MAX - n, "%s", rest) >= (int)(VPATH_MAX - n)) return -C3_ENAMETOOLONG;
    strlcpy(path, real, VPATH_MAX);
    return 0;
}

/* Does the place path leads to depend on something besides its text, which a rename may move? */
static bool from_folder(int dirfd, const char *path)
{
    return proc_link(path) || (dirfd != AT_FDCWD && path[0] != '/');
}

static bool link_closed(void *ctx, const char *link) { return perm_link_closed(ctx, link); }

/* Every path from a program becomes the path that is checked and used here, and nowhere below: the file system
 * follows no link, so a link put in afterwards gives an error, never another file (docs/system/links-design.md). */
long proc_realpath(struct proc *p, const char *cwd, const char *path, unsigned flags, char *abs)
{
    const struct vfs_closed closed = { link_closed, p };
    struct vfs_resolved res;
    int r = vfs_realpath(cwd, path, flags, p->is_system ? NULL : &closed, abs, &res);
    if (res.closed_link) abs[0] = 0;                /* refused without a prompt: there is nothing to ask about */
    /* the system image is not in the file system: its programs have no entry to walk to */
    if (r == VE_NOENT && !strncmp(abs, "/system/apps/", 13)) r = 0;
    /* /bin lists the commands of the system, but the shell of other programs (system(), make) is an ordinary program:
     * /bin/sh leads to the one of the developer tools where that is installed (docs/packages/developer-tools.md) */
    struct vstat st;
    if (!r && (flags & VFS_FOLLOW_LAST) && !strcmp(abs, "/bin/sh") && !vfs_stat("/usr/bin/sh", &st))
        strlcpy(abs, "/usr/bin/sh", VPATH_MAX);
    return r;                                       /* VE_* are errno values */
}

/* Where `path` of an *at() call leads, as `how` (PATH_*) says: 0 or an error. On an error abs is the path to run
 * the permission check on before the error is told, or empty. */
static long resolve_at(struct proc *p, int dirfd, const char *path, unsigned how, char *abs)
{
    abs[0] = 0;
    PATH_BUF(joined);
    if (!joined) return -C3_ENOMEM;
    if (proc_link(path)) {
        if (strlcpy(joined, path, VPATH_MAX) >= VPATH_MAX) return -C3_ENAMETOOLONG;
        long r = follow_proc_link(p, joined, how);
        if (r) return r;
        path = joined;
    } else if (from_folder(dirfd, path)) {
        const struct pfd *d = proc_fd(p, dirfd);
        if (!d) return -C3_EBADF;
        if (d->kind != PFD_DIR) return -C3_ENOTDIR;
        long r = vfs_path((int)(intptr_t)d->obj - 1, joined);      /* KFD(), defined below */
        if (r) return r;
        size_t n = strlen(joined);
        if (ksnprintf(joined + n, VPATH_MAX - n, "/%s", path) >= (int)(VPATH_MAX - n)) return -C3_ENAMETOOLONG;
    } else if (strlcpy(joined, path, VPATH_MAX) >= VPATH_MAX) {
        return -C3_ENAMETOOLONG;
    }
    if (how & PATH_AS_WRITTEN) return vfs_resolve(joined, abs);
    if ((how & PATH_NAME) && vfs_dot_name(path)) return -C3_EINVAL;

    /* One name below a folder descriptor: the folder's path holds no link (the VFS keeps it up to date through
     * renames), so only the name itself can be one. Unless it has to be followed there is nothing to walk. */
    if (from_folder(dirfd, path) && !strchr(path, '/') && strcmp(path, ".") && strcmp(path, "..")) {
        struct vstat st;
        long r = vfs_stat(joined, &st);
        bool follow = !(how & (PATH_NOFOLLOW | PATH_NAME | PATH_MKDIR));
        if (r || st.type != VT_LINK || !follow) {
            strlcpy(abs, joined, VPATH_MAX);
            return r == VE_NOENT && (how & (PATH_CREATE | PATH_MKDIR)) ? 0 : r;
        }
    }

    /* A call that removes, moves or makes the name itself: "x/" names x, which has to be a folder if it is there */
    bool slash = false;
    if (how & (PATH_NAME | PATH_MKDIR))
        for (size_t n = strlen(joined); n > 1 && joined[n - 1] == '/'; n--) { joined[n - 1] = 0; slash = true; }
    unsigned flags = (how & (PATH_NOFOLLOW | PATH_NAME | PATH_MKDIR) ? 0 : VFS_FOLLOW_LAST) |
                     (how & (PATH_CREATE | PATH_MKDIR) ? VFS_MISSING_LAST_OK : 0) |
                     (how & PATH_NO_LINKS || p->restrict_level == PROC_SERVER ? VFS_NO_LINKS : 0);
    long r = proc_realpath(p, current_task->cwd, joined, flags, abs);
    struct vstat st;
    if (!r && slash && !(how & PATH_MKDIR) && !vfs_stat(abs, &st) && st.type != VT_DIR) r = -C3_ENOTDIR;
    return r;
}

#define MOVE_TRIES  8               /* a folder keeps being renamed while the path is checked */
#define MOST_PATHS  2               /* of one call: rename */

/* Resolve and check the n paths of a call. They are the kernel's copies: each was copied in once and everything
 * is decided on the copy, as another thread may change the original at any time.
 *
 * A path from a folder descriptor also depends on where the folder is. The checks may wait for the user, so they
 * run without the hold on names. Then, with renames held off until the call has used its paths
 * (syscall_dispatch() lets go), each such path is made again: it has to be the one that was checked, or the whole
 * check is made anew. */
static long check_paths(struct proc *p, int n, const int *dirfd, char *const *path, char *const *abs,
                        int access, unsigned how)
{
    bool relative = false;
    for (int i = 0; i < n; i++) relative |= from_folder(dirfd[i], path[i]);
    for (int t = 0; t < MOVE_TRIES; t++) {
        for (int i = 0; i < n; i++) {
            long r = resolve_at(p, dirfd[i], path[i], how, abs[i]);
            /* A refusal comes before "not there": whoever may not look must not learn what exists */
            long no = abs[i][0] ? path_allowed(p, abs[i], access) : 0;
            if (no || r) return no ? no : r;
        }
        if (n == 2 && p->restrict_level == PROC_SERVER && !confine_same_root(p, abs[0], abs[1])) return -C3_EXDEV;
        if (!relative) return 0;
        vfs_names_hold();
        bool moved = false;
        for (int i = 0; i < n && !moved; i++) {
            if (!from_folder(dirfd[i], path[i])) continue;
            PATH_BUF(again);
            if (!again) { vfs_names_release(); return -C3_ENOMEM; }
            /* An error here means the same as another path: start over. So every error a caller sees comes from the
             * pass above, where the permission check comes first. */
            moved = resolve_at(p, dirfd[i], path[i], how, again) || strcmp(again, abs[i]) != 0;
        }
        if (!moved) return 0;
        vfs_names_release();
    }
    return -C3_EAGAIN;
}

static long copy_path(struct proc *p, char *path, uint64_t upath)
{
    long r = strncpy_from_user(p, path, upath, VPATH_MAX);
    if (r < 0) return r;
    if (!path[0]) return -C3_ENOENT;
    return 0;
}

static long user_paths(struct proc *p, int n, const int *dirfd, const uint64_t *upath, char *const *abs, int access,
                       unsigned how)
{
    PATH_BUF(first);
    PATH_BUF(second);
    if (!first || (n > 1 && !second)) return -C3_ENOMEM;
    char *const path[MOST_PATHS] = { first, second };
    for (int i = 0; i < n; i++) {
        long r = copy_path(p, path[i], upath[i]);
        if (r) return r;
    }
    return check_paths(p, n, dirfd, path, abs, access, how);
}

/* The quick way for the calls that open or stat: the path as written, if the process may use it without anybody
 * being asked. The operation then does the one lookup, and fails if there is a link on the way; only then is the
 * path walked (check_paths) and the walked path checked. */
static bool written_path(struct proc *p, int dirfd, const char *path, char *abs, int access)
{
    return !from_folder(dirfd, path) && vfs_plain_path(current_task->cwd, path, abs) && path_granted(p, abs, access);
}

/* The path of a folder that no walk is needed for, as a plain path in abs: one written out in full, "/", or "." and
 * ".." (the working directory holds no link, so its parent is the one of its name). */
static bool written_folder(const char *path, char *abs)
{
    if (!strcmp(path, ".") || !strcmp(path, "..")) {
        if (strlcpy(abs, current_task->cwd, VPATH_MAX) >= VPATH_MAX || abs[0] != '/') return false;
        char *last = strrchr(abs, '/');
        if (path[1]) last[last == abs] = 0;
        return true;
    }
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') n--;
    if (n == 1 && path[0] == '/') return strlcpy(abs, "/", VPATH_MAX) > 0;
    PATH_BUF(bare);
    if (!bare) return false;
    strlcpy(bare, path, n + 1);
    return vfs_plain_path(current_task->cwd, bare, abs);
}

/* May p use abs as one of the folders above its own, and is it a folder? */
static bool folder_above(struct proc *p, const char *abs, struct vstat *st, uint64_t *ino)
{
    if (p->is_system || p->restrict_level || (p->deny & PROC_NO_FILES) || !perm_path_ancestor(p, abs)) return false;
    return !vfs_stat_ino(abs, st, ino) && st->type == VT_DIR;
}

/* A developer tool goes down to its folder from "/" (mkdir -p does): it may make a folder above ~/Developer its
 * working directory, and hold it open as PFD_PASS to do so. It is never listed. */
static bool may_pass(struct proc *p, const char *abs)
{
    struct vstat st;
    uint64_t ino;
    return proc_is_developer(p) && folder_above(p, abs, &st, &ino);
}

/* What is told about such a folder: no size, times or link count, which would tell that something changed in a
 * folder the process cannot list */
static void bare_folder(struct vstat *st)
{
    *st = (struct vstat){ .type = st->type, .mode = st->mode, .uid = st->uid, .gid = st->gid, .nlink = 1 };
}

long proc_passed_stat(const struct pfd *f, struct vstat *st, uint64_t *ino)
{
    int r = vfs_fstat_ino((int)(intptr_t)f->obj - 1, st, ino);
    if (!r) bare_folder(st);
    return r;
}

/* SQLite and realpath() stat every folder of a path, so an app may stat the ones above its own folders
 * (docs/security/sandbox-design.md, "Path rule"). Only for a path of written_folder(): it never goes through the walk, whose
 * success or failure could tell what else exists. abs is the plain form of the path. */
static bool stat_ancestor(struct proc *p, const char *abs, struct vstat *st, uint64_t *ino)
{
    if (!folder_above(p, abs, st, ino)) return false;
    bare_folder(st);
    return true;
}

static long stat_path(struct proc *p, int dirfd, uint64_t upath, bool follow, int access, bool ancestors,
                      struct vstat *st, uint64_t *ino)
{
    PATH_BUF(path);
    PATH_BUF(abs);
    if (!path || !abs) return -C3_ENOMEM;
    char *const paths[] = { path }, *const out[] = { abs };
    long r = copy_path(p, path, upath);
    if (r) return r;
    if (written_path(p, dirfd, path, abs, access)) {
        r = vfs_stat_ino(abs, st, ino);
        bool link = r == VE_NOTDIR || (!r && follow && st->type == VT_LINK);
        if (!link) return r;
    }
    if (ancestors && !from_folder(dirfd, path) && written_folder(path, abs) && stat_ancestor(p, abs, st, ino))
        return 0;
    r = check_paths(p, 1, &dirfd, paths, out, access, follow ? 0 : PATH_NOFOLLOW);
    return r ? r : vfs_stat_ino(abs, st, ino);
}

long user_stat_at(struct proc *p, int dirfd, uint64_t upath, bool follow, struct vstat *st, uint64_t *ino)
{
    return stat_path(p, dirfd, upath, follow, PERM_ACC_READ, true, st, ino);
}

long user_path_at(struct proc *p, int dirfd, uint64_t upath, char *abs, int access, unsigned how)
{
    return user_paths(p, 1, &dirfd, &upath, &abs, access, how);
}

/* As user_path_at() for a path the kernel holds already (the name in a socket address) */
long kernel_path_at(struct proc *p, int dirfd, char *path, char *abs, int access, unsigned how)
{
    char *const paths[] = { path }, *const out[] = { abs };
    return check_paths(p, 1, &dirfd, paths, out, access, how);
}

long user_path(struct proc *p, uint64_t upath, char *abs, int access, unsigned how)
{
    return user_path_at(p, AT_FDCWD, upath, abs, access, how);
}

/* ---- files ---- */
enum { O_ACCMODE = 3, O_CREAT = 0100, O_EXCL = 0200, O_TRUNC = 01000, O_APPEND = 02000, O_NONBLOCK = 04000,
       O_DIRECTORY = ABI_O_DIRECTORY, O_NOFOLLOW = ABI_O_NOFOLLOW };
enum { AT_SYMLINK_NOFOLLOW = 0x100 };

#define KFD(obj) ((int)(intptr_t)(obj) - 1)

static long kf_read(void *obj, void *buf, size_t n)        { return vfs_read(KFD(obj), buf, (uint32_t)n); }
static long kf_write(void *obj, const void *buf, size_t n) { return vfs_write(KFD(obj), buf, (uint32_t)n); }
static void kf_close(void *obj) { vfs_close(KFD(obj)); }
static bool kf_ref(void *obj) { return vfs_share(KFD(obj)) == 0; }

/* A device file is a file of the VFS whose other operations come from its driver (devfile.h) */
#define L_FICLONE 0x40049409u            /* _IOW(0x94, 9, int): make this file a copy of the one of descriptor arg */

static long kf_ioctl(void *obj, unsigned long req, uint64_t arg, struct proc *p)
{
    void *dev;
    const struct fdops *d = vfs_devfile(KFD(obj), &dev);
    if (!d && req == L_FICLONE) return proc_clone_file(p, KFD(obj), (int)arg);
    return d && d->ioctl ? d->ioctl(dev, req, arg, p) : -C3_ENOTTY;
}

bool proc_devfile(struct proc *p, int fd, const struct fdops **ops, void **obj)
{
    struct pfd *f = proc_fd(p, fd);
    if (!f || f->kind != PFD_FILE) return false;
    *ops = vfs_devfile(KFD(f->obj), obj);
    return *ops != NULL;
}

static long kf_nonblock(void *obj, bool on)
{
    void *dev;
    const struct fdops *d = vfs_devfile(KFD(obj), &dev);
    return d && d->nonblock ? d->nonblock(dev, on) : 0;
}

static unsigned kf_poll(void *obj)
{
    void *dev;
    const struct fdops *d = vfs_devfile(KFD(obj), &dev);
    if (!d || !d->poll) return POLLIN | POLLOUT;
    poll_watch(dev);
    return d->poll(dev);
}

/* A device file is more than the bytes of a file: a restricted process does not keep one */
static bool kf_keep(void *obj)
{
    void *dev;
    return !vfs_devfile(KFD(obj), &dev);
}

static const struct fdops file_ops = { .read = kf_read, .write = kf_write, .ioctl = kf_ioctl, .close = kf_close,
                                       .nonblock = kf_nonblock, .ref = kf_ref, .poll = kf_poll, .keep = kf_keep };
static const struct fdops dir_ops = { NULL, NULL, NULL, kf_close };

/* dir_ops has no .ref, so that a folder is not handed to another program (C3_spawn, a socket). A copy of the
 * process itself gets its folders, as on Linux. */
bool proc_folder_share(const struct pfd *f)
{
    return f->ops == &dir_ops && kf_ref(f->obj);
}

static long install_kfd(struct proc *p, int kfd, int kind, uint32_t flags)
{
    int fd = proc_fd_install(p, kind == PFD_DIR || kind == PFD_PASS ? &dir_ops : &file_ops, (void *)(intptr_t)(kfd + 1));
    if (fd < 0) { vfs_close(kfd); return fd; }
    proc_slot(p, fd)->kind = (uint8_t)kind;
    proc_slot(p, fd)->flags = flags;
    if (kind == PFD_FILE && (flags & O_NONBLOCK)) kf_nonblock(proc_slot(p, fd)->obj, true);
    return fd;
}

long proc_fd_install_readonly(struct proc *p, int kfd)
{
    return install_kfd(p, kfd, PFD_FILE, PFD_CLOEXEC);         /* 0 in the access bits: O_RDONLY */
}

long proc_fd_install_given(struct proc *p, int kfd)
{
    return install_kfd(p, kfd, PFD_FILE, 2 /* O_RDWR */ | PFD_CLOEXEC | PFD_GIVEN);
}

int proc_fd_ino(const struct pfd *f, uint64_t *ino)
{
    struct vstat st;
    return f->ops == &file_ops && !vfs_fstat_ino(KFD(f->obj), &st, ino) ? 0 : -1;
}

long proc_fd_sync(const struct pfd *f) { return f && f->ops == &file_ops ? vfs_fsync(KFD(f->obj)) : -C3_EBADF; }

long proc_fd_chmod(const struct pfd *f, uint16_t mode)
{
    return f && f->ops == &file_ops ? vfs_fchmod(KFD(f->obj), mode) : -C3_EBADF;
}

bool proc_fd_plain_readonly(const struct pfd *f)
{
    struct vstat st;
    uint64_t ino;
    void *dev;
    return f->kind == PFD_FILE && f->ops == &file_ops && !(f->flags & O_ACCMODE) &&
           !vfs_fstat_ino(KFD(f->obj), &st, &ino) && st.type == VT_FILE && !vfs_devfile(KFD(f->obj), &dev);
}

void proc_fd_rewind(const struct pfd *f) { vfs_seek(KFD(f->obj), 0, VS_SET); }

int proc_fd_file_path(const struct pfd *f, char *out)
{
    return f->ops == &file_ops && !vfs_path(KFD(f->obj), out) ? 0 : -1;
}

void proc_fd_set_file(struct proc *p, int fd, int kfd, uint32_t flags)
{
    *proc_slot(p, fd) = (struct pfd){ &file_ops, (void *)(intptr_t)(kfd + 1), PFD_FILE, flags };
}

/* openat() on the path that was checked */
static long open_checked(struct proc *p, const char *abs, const uint64_t *a)
{
    long r;
    int flags = (int)a[2], acc = flags & O_ACCMODE;
    if (!strncmp(abs, "/dev/", 5)) vfs_names_release();    /* a device may make the call wait; it has no other name */
#ifdef CONFIG_AUDIO                                 /* /dev/dsp and /dev/mixer (audio/dev_dsp.c) */
    if ((r = audio_dev_open(p, abs, flags)) != -C3_ENOENT) return r;
#endif
    if (p->no_gpu && !strcmp(abs, "/dev/gpu0")) return -C3_EACCES;     /* before anybody is asked for the permission */
    if (!p->is_system && !strncmp(abs, "/dev/", 5)) {       /* a device file may ask for a permission of its own */
        const struct devfile *df = devfile_find(abs + 5);
        if (df && df->perm && (r = perm_check(p, df->perm)) < 0) return r;
    }
    struct vstat st;
    int missing = vfs_stat(abs, &st), exists = !missing;    /* 0, or why there is nothing to see: a VE_* errno */
    if (exists && (flags & O_CREAT) && (flags & O_EXCL)) return -C3_EEXIST;
    if (exists && st.type == VT_DIR) {
        if (acc != 0) return -C3_EISDIR;
        int kfd = vfs_opendir(abs);
        return kfd < 0 ? kfd : install_kfd(p, kfd, PFD_DIR, (uint32_t)flags);
    }
    if (flags & O_DIRECTORY) return exists ? -C3_ENOTDIR : missing;
    /* O_EXCL is decided by the VFS, under its lock: the check above is only the early answer */
    int vf = (acc != 1 ? VO_READ : 0) | (acc != 0 ? VO_WRITE : 0) | ((flags & O_CREAT) ? VO_CREAT : 0) |
             ((flags & O_TRUNC) ? VO_TRUNC : 0) | ((flags & O_APPEND) ? VO_APPEND : 0) | ((flags & O_EXCL) ? VO_EXCL : 0);
    /* a file that is created gets the mode asked for, less the umask (022, sys_umask) */
    struct vfs_fifo pipe;
    int kfd = vfs_create_or_fifo(abs, vf, (uint16_t)((flags & O_CREAT) ? a[3] & 0777 & ~022u : 0644), &pipe);
    if (kfd == VFS_IS_FIFO) return fifo_open(p, pipe, flags);
    return kfd < 0 ? kfd : install_kfd(p, kfd, PFD_FILE, (uint32_t)flags);
}

/* open() of a folder above a developer tool's own: a descriptor for fchdir() and fstat() alone */
static long open_passed(struct proc *p, const char *abs, int flags)
{
    int kfd = vfs_opendir(abs);
    return kfd < 0 ? kfd : install_kfd(p, kfd, PFD_PASS, (uint32_t)flags);
}

/* /proc/self/exe opens the program's own file, which it may read whatever its sandbox: its bytes are in its memory
 * already. Rust's backtraces read their symbols from it. */
static long open_self(struct proc *p, int self, int flags, char *abs)
{
    if (self != SELF_EXE) return self_open(p, self, flags);
    strlcpy(abs, p->exe, VPATH_MAX);
    const uint64_t a[4] = { 0, 0, (uint64_t)flags & ~(uint64_t)(O_CREAT | O_TRUNC | O_APPEND | O_ACCMODE), 0 };
    return open_checked(p, abs, a);
}

static long sys_openat(struct proc *p, const uint64_t *a)
{
    PATH_BUF(path);
    PATH_BUF(abs);
    if (!path || !abs) return -C3_ENOMEM;
    char *const paths[] = { path }, *const out[] = { abs };
    int flags = (int)a[2], acc = flags & O_ACCMODE, dirfd = (int)a[0];
    bool wr = acc != 0 || (flags & (O_CREAT | O_TRUNC | O_APPEND));
    int self = self_path(p, a[1]);
    if (self && p->restrict_level == PROC_SERVER) return -C3_EACCES;
    if (self) return wr ? -C3_EACCES : open_self(p, self, flags, abs);
    int access = (acc != 1 ? PERM_ACC_READ : 0) | (wr ? PERM_ACC_WRITE : 0);
    long r = copy_path(p, path, a[1]);
    if (r) return r;
    if (written_path(p, dirfd, path, abs, access)) {
        r = open_checked(p, abs, a);
        if (r != -C3_ELOOP && r != -C3_ENOTDIR) return r;       /* no link was met */
    }
    if (!wr && !from_folder(dirfd, path) && written_folder(path, abs) && may_pass(p, abs))
        return open_passed(p, abs, flags);
    /* a link itself is meant with O_NOFOLLOW, and by a file that must not exist yet */
    unsigned how = ((flags & O_NOFOLLOW) || ((flags & O_CREAT) && (flags & O_EXCL)) ? PATH_NOFOLLOW : 0) |
                   ((flags & O_CREAT) ? PATH_CREATE : 0);
    r = check_paths(p, 1, &dirfd, paths, out, access, how);
    return r ? r : open_checked(p, abs, a);
}
SYSCALL(SYS_openat, PERM_NONE, sys_openat);

/* openat2(): openat() that can be told to meet no link and to stay below its folder (docs/system/links-design.md) */
struct open_how { uint64_t flags, mode, resolve; };
enum { RESOLVE_NO_SYMLINKS = 0x04, RESOLVE_BENEATH = 0x08 };
/* The flags it takes: what openat() here knows, and those that change nothing here. O_LARGEFILE, like
 * O_DIRECTORY and O_NOFOLLOW, is the architecture's (abi.h). */
enum { O_NOCTTY = 0400, O_DSYNC = 010000, O_LARGEFILE = ABI_O_LARGEFILE, O_SYNC = 04010000, O_CLOEXEC = 02000000,
       OPEN_FLAGS = O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND | O_NONBLOCK | O_DIRECTORY | O_NOFOLLOW |
                    O_NOCTTY | O_DSYNC | O_LARGEFILE | O_SYNC | O_CLOEXEC };

static bool has_parent_name(const char *path)
{
    for (const char *s = path; *s; s += strcspn(s, "/")) {
        while (*s == '/') s++;
        if (s[0] == '.' && s[1] == '.' && (!s[2] || s[2] == '/')) return true;
    }
    return false;
}

static long sys_openat2(struct proc *p, const uint64_t *a)
{
    struct open_how how;
    uint64_t size = a[3];
    if (size < sizeof(how)) return -C3_EINVAL;
    if (size > PAGE_SIZE) return -C3_E2BIG;
    if (copy_from_user(p, &how, a[2], sizeof(how))) return -C3_EFAULT;
    for (uint64_t at = sizeof(how); at < size; at++) {      /* a longer form from a newer program: nothing we miss */
        char c;
        if (copy_from_user(p, &c, a[2] + at, 1)) return -C3_EFAULT;
        if (c) return -C3_E2BIG;
    }
    if ((how.resolve & ~(uint64_t)(RESOLVE_NO_SYMLINKS | RESOLVE_BENEATH)) || (how.flags & ~(uint64_t)OPEN_FLAGS))
        return -C3_EINVAL;
    if (how.mode & ~(uint64_t)07777 || (how.mode && !(how.flags & O_CREAT))) return -C3_EINVAL;
    const uint64_t as_openat[4] = { a[0], a[1], how.flags, how.mode };
    if (!how.resolve) return sys_openat(p, as_openat);

    PATH_BUF(path);
    PATH_BUF(abs);
    if (!path || !abs) return -C3_ENOMEM;
    char *const paths[] = { path }, *const out[] = { abs };
    int flags = (int)how.flags, acc = flags & O_ACCMODE, dirfd = (int)a[0];
    bool wr = acc != 0 || (flags & (O_CREAT | O_TRUNC | O_APPEND)), beneath = how.resolve & RESOLVE_BENEATH;
    long r = copy_path(p, path, a[1]);
    if (r) return r;
    /* below the folder: no path from the root and no "..", which is refused also where it would stay below */
    if (beneath && (path[0] == '/' || has_parent_name(path))) return -C3_EXDEV;
    int self = self_path(p, a[1]);
    if (self) return wr ? -C3_EACCES : open_self(p, self, flags, abs);  /* as openat(): no file, no link */
    unsigned ph = PATH_NO_LINKS | ((flags & O_NOFOLLOW) || ((flags & O_CREAT) && (flags & O_EXCL)) ? PATH_NOFOLLOW : 0) |
                  ((flags & O_CREAT) ? PATH_CREATE : 0);
    r = check_paths(p, 1, &dirfd, paths, out, (acc != 1 ? PERM_ACC_READ : 0) | (wr ? PERM_ACC_WRITE : 0), ph);
    /* with BENEATH alone a link is a way that may leave the folder; nothing falls back to a walk that follows it */
    if (r == -C3_ELOOP && beneath && !(how.resolve & RESOLVE_NO_SYMLINKS)) return -C3_EXDEV;
    return r ? r : open_checked(p, abs, as_openat);
}
SYSCALL(SYS_openat2, PERM_NONE, sys_openat2);

static long sys_close(struct proc *p, const uint64_t *a)
{
    if (a[0] >= PROC_FD_MAX || !proc_fd_used(p, (int)a[0])) return -C3_EBADF;
    epoll_forget(p, (int)a[0]);
    proc_fd_close(p, (int)a[0]);
    /* If that was a socket, its close was only noted (it can wait inside the network stack, and the same code
     * runs when dead processes are cleaned up). A program that closes a connection expects the other side to
     * see the end now, not when the system is next idle: start the closing here. One read when nothing waits. */
    net_close_retry();
    return 0;
}
SYSCALL(SYS_close, PERM_NONE, sys_close);

/* close_range(first, last, flags): glibc's posix_spawn() needs it, and with it Python's subprocess.
 * CLOSE_RANGE_UNSHARE is refused: the threads of a process always share their descriptors. */
static long sys_close_range(struct proc *p, const uint64_t *a)
{
    enum { CLOSE_RANGE_CLOEXEC = 4 };
    uint32_t first = (uint32_t)a[0], last = (uint32_t)a[1], flags = (uint32_t)a[2];
    if (first > last || (flags & ~(uint32_t)CLOSE_RANGE_CLOEXEC)) return -C3_EINVAL;
    for (uint32_t fd = first; fd <= last && fd < PROC_FD_MAX; fd++) {
        if (!proc_fd_used(p, (int)fd)) continue;
        if (flags) {
            proc_slot(p, (int)fd)->flags |= PFD_CLOEXEC;
            continue;
        }
        epoll_forget(p, (int)fd);
        proc_fd_close(p, (int)fd);
    }
    if (!flags) net_close_retry();                      /* as in sys_close() */
    return 0;
}
SYSCALL(SYS_close_range, PERM_NONE, sys_close_range);

/* Reads and writes go straight between the file and the pages of the process. For a file, pages that follow one
 * another in physical memory are passed in one call, so that the disk can take them in one request; where they
 * do not, the run is gathered in a buffer of adjacent pages (rw_gathered): how a process's buffer happens to
 * lie in memory must not decide how fast it copies. The limit bounds how long the file system is held for
 * one call. A run of a larger call ends on a block boundary of the file (run_end). */
#define RW_RUN  (128u << 10)
#define RW_PAGEWISE (-0x40000000L)       /* no errno value */

/* Up to `len` bytes (at most RW_RUN) of a file on the disk through a buffer of our own. RW_PAGEWISE: not
 * possible (no memory for the buffer, or a page of the process is not there), nothing was done and the caller
 * goes page by page. Only for what cannot wait without end: the buffer is held with kills postponed, so that
 * a kill that comes while the file system works does not end the task before the pages are given back. */
static long rw_gathered(struct proc *p, struct pfd *f, uint64_t ubuf, size_t len, bool write)
{
    unsigned pages = (unsigned)((len + PAGE_SIZE - 1) / PAGE_SIZE);
    long r = RW_PAGEWISE;
    task_nokill_enter();
    uint8_t *buf = page_alloc(pages);
    if (!buf) goto done;
    /* every page is looked up before the file is touched: a read must not move on and then find no room */
    size_t have = 0;
    while (have < len) {
        size_t n = PAGE_SIZE - (size_t)((ubuf + have) & (PAGE_SIZE - 1));
        if (n > len - have) n = len - have;
        /* a copy, not a pointer into the page: it may be gone by the time the bytes are used */
        bool ok;
        if (write) ok = copy_from_user(p, buf + have, ubuf + have, n) == 0;
        else {                                  /* only a look: the bytes go back with copy_to_user() */
            bool locked = proc_mm_lock(p);      /* other threads may be changing the page tables */
            ok = user_page(p, ubuf + have, true) != NULL;
            proc_mm_unlock(p, locked);
        }
        if (!ok) break;
        have += n;
    }
    /* a write takes what could be had, a partial count; a read of which a part cannot arrive is not started */
    if (write ? have > 0 : have == len) {
        r = write ? f->ops->write(f->obj, buf, have) : f->ops->read(f->obj, buf, len);
        if (!write && r > 0 && copy_to_user(p, ubuf, buf, (size_t)r)) r = -C3_EFAULT;
    }
    page_free_n(buf, pages);
done:
    task_nokill_leave();
    return r;
}

/* A file that lives on the disk: not a device file, whose read may wait for as long as it likes */
static bool on_disk(const struct pfd *f)
{
    void *dev;
    return f->kind == PFD_FILE && !vfs_devfile(KFD(f->obj), &dev);
}

/* The longest first part of `len` bytes (at least a block) of a file on the disk that ends on a block boundary of
 * the file. A call of more than one run is cut there, not where a page of the process's buffer ends: a block
 * that two runs share would be read, merged and written twice. After an open with O_APPEND the position is the
 * end of the file only from the first write on, so the first run of such a call may still end inside a block. */
static size_t run_end(const struct pfd *f, size_t len)
{
    int64_t pos = vfs_seek(KFD(f->obj), 0, 1);
    return pos < 0 ? len : len - (size_t)(((uint64_t)pos + len) & (PAGE_SIZE - 1));
}

/* A read of whole records (fdops.records) */
static long rw_records(struct proc *p, struct pfd *f, uint64_t ubuf, size_t n)
{
    uint8_t buf[512];
    long r = f->ops->read(f->obj, buf, n < sizeof(buf) ? n : sizeof(buf));
    if (r > 0 && copy_to_user(p, ubuf, buf, (size_t)r)) r = -C3_EFAULT;
    return r;
}

/* at: NULL to read or write at the position, else the place of a pread64() or pwrite64() of an object that has
 * fdops.pread and pwrite (a file of the disk gets there by seeking, prw()) */
static long rw(struct proc *p, int fd, uint64_t ubuf, size_t n, bool write, const uint64_t *at)
{
    struct pfd *f = proc_fd(p, fd);
    if (!f) return -C3_EBADF;
    if (!f->ops || !(write ? (void *)f->ops->write : (void *)f->ops->read)) return f->kind == PFD_DIR || f->kind == PFD_PASS ? -C3_EISDIR : -C3_EINVAL;
    if (!write && n && !at && f->ops->records) return rw_records(p, f, ubuf, n);
    bool shared = proc_mem_shared(p), in_turn = !proc_alone() && f->kind == PFD_FILE;
    if (in_turn) rmutex_lock(&p->pos_lock);
    long total = 0;
    while (n) {
        size_t chunk = PAGE_SIZE - (size_t)(ubuf & (PAGE_SIZE - 1));
        if (chunk > n) chunk = n;
        /* with other threads, the pages of the run stay even if one of them unmaps the range meanwhile */
        bool locked;
        void *k = user_page_held(p, ubuf, !write, &locked);
        if (!k) {
            if (!total) total = -C3_EFAULT;
            break;
        }
        while (f->kind == PFD_FILE && chunk < n && chunk < RW_RUN) {
            /* a page that cannot be had ends the run; the next turn reports the fault */
            void *next = user_page_next(p, ubuf + chunk, !write);
            if (next != (uint8_t *)k + chunk) break;
            chunk += n - chunk < PAGE_SIZE ? n - chunk : PAGE_SIZE;
        }
        bool pinned = !shared || user_pin(k, (unsigned)((((uintptr_t)k & (PAGE_SIZE - 1)) + chunk + PAGE_SIZE - 1) / PAGE_SIZE));
        proc_mm_unlock(p, locked);                  /* before rw_gathered(): it copies to and from the process itself */
        long r = RW_PAGEWISE;
        if (chunk < n && on_disk(f)) {          /* the contiguous pages do not take all that is left */
            size_t run = n > RW_RUN ? run_end(f, RW_RUN) : n;
            if (chunk < run) {
                r = rw_gathered(p, f, ubuf, run, write);
                if (r != RW_PAGEWISE) chunk = run;
            } else chunk = run_end(f, chunk);   /* n > RW_RUN: they reach past a whole run */
        }
        if (r == RW_PAGEWISE) {
            uint64_t off = at ? *at + (uint64_t)total : 0;
            r = !pinned ? -C3_ENOMEM
                : at ? (write ? f->ops->pwrite(f->obj, k, chunk, off) : f->ops->pread(f->obj, k, chunk, off))
                : write ? f->ops->write(f->obj, k, chunk) : f->ops->read(f->obj, k, chunk);
            /* The data went in by the pages' own address, and msync() in another thread may have taken the mark of
             * a shared mapping away while this one slept: mark the pages written again. */
            if (!write && r > 0 && p->mem->written)
                for (uint64_t va = ubuf; va < ubuf + (uint64_t)r; va = (va | (PAGE_SIZE - 1)) + 1)
                    user_page(p, va, true);
        }
        if (shared) user_unpin();
        if (r < 0) {
            if (!total) total = r;
            break;
        }
        total += r;
        if ((size_t)r < chunk) break;                                   /* short: end of file or all there is */
        /* a terminal's line */
        if (!write && !at && f->kind != PFD_FILE && !(f->ops->more && f->ops->more(f->obj))) break;
        ubuf += chunk; n -= chunk;
    }
    if (in_turn) rmutex_unlock(&p->pos_lock);
    if (write && total == -C3_EPIPE) signal_broken_pipe(p);
    return total;
}

static long sys_read(struct proc *p, const uint64_t *a)  { return rw(p, (int)a[0], a[1], a[2], false, NULL); }
static long sys_write(struct proc *p, const uint64_t *a) { return rw(p, (int)a[0], a[1], a[2], true, NULL); }
SYSCALL(SYS_read, PERM_NONE, sys_read);
SYSCALL(SYS_write, PERM_NONE, sys_write);

static long prw(struct proc *p, const uint64_t *a, bool write);

/* readv/writev, and with at: preadv/pwritev from that offset of the file */
static long rwv(struct proc *p, const uint64_t *a, bool write, const uint64_t *at)
{
    enum { IOV_MAX = 1024, BATCH = 16 };                    /* Linux's UIO_MAXIOV; read in from the program by 16 */
    struct { uint64_t base, len; } iov[BATCH];
    if (a[2] > IOV_MAX) return -C3_EINVAL;
    long total = 0;
    for (uint64_t i = 0; i < a[2]; i++) {
        if (i % BATCH == 0 && copy_from_user(p, iov, a[1] + i * 16, (a[2] - i < BATCH ? a[2] - i : BATCH) * 16))
            return total ? total : -C3_EFAULT;
        uint64_t base = iov[i % BATCH].base, len = iov[i % BATCH].len;
        if (!len) continue;
        long r;
        if (at) {
            const uint64_t one[4] = { a[0], base, len, *at + (uint64_t)total };
            r = prw(p, one, write);
        } else {
            r = rw(p, (int)a[0], base, len, write, NULL);
        }
        if (r < 0) return total ? total : r;
        total += r;
        if ((uint64_t)r < len) break;
    }
    return total;
}

static int file_kfd(struct proc *p, int fd)
{
    struct pfd *f = proc_fd(p, fd);
    return f && (f->kind == PFD_FILE || f->kind == PFD_DIR) ? KFD(f->obj) : -C3_EBADF;
}

static long sys_lseek(struct proc *p, const uint64_t *a)
{
    struct pfd *f = proc_fd(p, (int)a[0]);
    if (!f) return -C3_EBADF;
    if (a[2] <= 2 && memfd_is(f)) return memfd_seek(f->obj, (int64_t)a[1], (int)a[2]);
    if (f->ops && f->ops->lseek) return f->ops->lseek(f->obj, (int64_t)a[1], (int)a[2]);
    if (f->kind != PFD_FILE) return -C3_ESPIPE;
    if (a[2] > 2) return -C3_EINVAL;
    return (long)vfs_seek(KFD(f->obj), (int64_t)a[1], (int)a[2]);
}
SYSCALL(SYS_lseek, PERM_NONE, sys_lseek);

static long prw(struct proc *p, const uint64_t *a, bool write)
{
    const struct pfd *f = proc_fd(p, (int)a[0]);
    if (f && f->ops && (write ? (void *)f->ops->pwrite : (void *)f->ops->pread)) {
        uint64_t off = a[3];
        /* a negative offset, or an end past the largest one */
        if (off > INT64_MAX || a[2] > INT64_MAX - off) return -C3_EINVAL;
        return rw(p, (int)a[0], a[1], a[2], write, &off);
    }
    int k = file_kfd(p, (int)a[0]);
    if (k < 0) return k;
    bool in_turn = !proc_alone();                       /* no other thread moves the position in between */
    if (in_turn) rmutex_lock(&p->pos_lock);
    long r = -C3_ESPIPE;
    int64_t old = vfs_seek(k, 0, 1);
    if (old >= 0 && vfs_seek(k, (int64_t)a[3], 0) >= 0) {
        r = rw(p, (int)a[0], a[1], a[2], write, NULL);
        vfs_seek(k, old, 0);
    }
    if (in_turn) rmutex_unlock(&p->pos_lock);
    return r;
}
static long sys_pread64(struct proc *p, const uint64_t *a)  { return prw(p, a, false); }
static long sys_pwrite64(struct proc *p, const uint64_t *a) { return prw(p, a, true); }
SYSCALL(SYS_pread64, PERM_NONE, sys_pread64);
SYSCALL(SYS_pwrite64, PERM_NONE, sys_pwrite64);

static long sys_readv(struct proc *p, const uint64_t *a)   { return rwv(p, a, false, NULL); }
static long sys_writev(struct proc *p, const uint64_t *a)  { return rwv(p, a, true, NULL); }
static long sys_preadv(struct proc *p, const uint64_t *a)  { return rwv(p, a, false, &a[3]); }
static long sys_pwritev(struct proc *p, const uint64_t *a) { return rwv(p, a, true, &a[3]); }
SYSCALL(SYS_readv, PERM_NONE, sys_readv);
SYSCALL(SYS_writev, PERM_NONE, sys_writev);
SYSCALL(SYS_preadv, PERM_NONE, sys_preadv);
SYSCALL(SYS_pwritev, PERM_NONE, sys_pwritev);

/* ino: the file system's number of the file, 0 where there is none. A dynamic linker tells libraries apart by it,
 * so it must not be the same for all files. */
static long put_stat(struct proc *p, uint64_t ubuf, const struct vstat *st, uint64_t ino, uint64_t blocks)
{
    struct linux_stat ls;
    memset(&ls, 0, sizeof(ls));
    ls.mode = st->mode | (st->mode & 0170000u ? 0 :          /* a pipe says itself what it is */
                          st->type == VT_DIR ? 0040000u : st->type == VT_DEV ? 0020000u :
                          st->type == VT_LINK ? 0120000u : st->type == VT_FIFO ? 0010000u : st->type == VT_SOCK ? 0140000u : 0100000u);
    ls.nlink = st->nlink ? st->nlink : 1; ls.uid = st->uid; ls.gid = st->gid;
    ls.size = (int64_t)st->size; ls.blksize = 4096; ls.blocks = (int64_t)blocks;
    ls.atime = st->atime; ls.atime_ns = st->atime_ns; ls.mtime = st->mtime; ls.mtime_ns = st->mtime_ns;
    ls.ctime = st->ctime; ls.ctime_ns = st->ctime_ns;
    ls.ino = ino ? ino : 1;
    if (st->type == VT_DEV) ls.rdev = vfs_device_number(ino);
    return copy_to_user(p, ubuf, &ls, sizeof(ls));
}

static long sys_fstat(struct proc *p, const uint64_t *a)
{
    struct pfd *f = proc_fd(p, (int)a[0]);
    struct vstat st;
    uint64_t ino = 0;
    if (!f) return -C3_EBADF;
    memset(&st, 0, sizeof(st));
    if (memfd_is(f)) memfd_stat(f->obj, &st);
    else if (pipe_is(f)) st.mode = 0010600;                 /* S_IFIFO: make's jobserver is asked about this */
    else if (f->kind == PFD_PASS) {
        long r = proc_passed_stat(f, &st, &ino);
        if (r) return r;
    } else if (fifo_is(f)) {
        int r = fifo_stat(f, &st, &ino);
        if (r) return r;
    } else if (f->kind == PFD_FILE || f->kind == PFD_DIR) {
        int r = vfs_fstat_ino(KFD(f->obj), &st, &ino);
        if (r) return r;
    } else { st.type = VT_DEV; st.mode = 0620; }
    return put_stat(p, a[1], &st, ino, memfd_is(f) ? memfd_blocks(f->obj) : (st.size + 511) / 512);
}
SYSCALL(SYS_fstat, PERM_NONE, sys_fstat);

static long sys_newfstatat(struct proc *p, const uint64_t *a)
{
    char c = 0;
    if ((a[3] & 0x1000) && copy_from_user(p, &c, a[1], 1) == 0 && !c) {        /* AT_EMPTY_PATH: fstat */
        uint64_t b[2] = { a[0], a[2] };
        return sys_fstat(p, b);
    }
    struct vstat st;
    uint64_t ino = 0;
    long r = user_stat_at(p, (int)a[0], a[1], !(a[3] & AT_SYMLINK_NOFOLLOW), &st, &ino);
    vfs_names_release();                /* the path has been used, and put_stat() writes user memory */
    return r ? r : put_stat(p, a[2], &st, ino, (st.size + 511) / 512);
}
SYSCALL(SYS_newfstatat, PERM_NONE, sys_newfstatat);

static long sys_faccessat(struct proc *p, const uint64_t *a)
{
    struct vstat st;
    uint64_t ino;
    return stat_path(p, (int)a[0], a[1], true, (a[2] & 2) ? PERM_ACC_WRITE : PERM_ACC_READ, false, &st, &ino);
}
SYSCALL(SYS_faccessat, PERM_NONE, sys_faccessat);

static long sys_getdents64(struct proc *p, const uint64_t *a)
{
    struct pfd *f = proc_fd(p, (int)a[0]);
    if (!f) return -C3_EBADF;
    if (f->kind == PFD_PASS) return -C3_EACCES;         /* passed through, never listed */
    if (f->kind != PFD_DIR) return -C3_ENOTDIR;
    uint64_t out = a[1], left = a[2];
    long total = 0;
    struct { uint64_t ino; int64_t off; uint16_t reclen; uint8_t type; char name[VNAME_MAX + 5]; } __attribute__((packed)) d;
    while (left >= sizeof(d)) {             /* room for the longest entry, so none is read and then dropped */
        struct vdirent de;
        uint64_t ino;
        int r = vfs_readdir_ino(KFD(f->obj), &de, &ino);
        if (r < 0) return total ? total : r;
        if (r == 0) break;
        if (confine_hides(p, de.name)) continue;
        size_t nl = strlen(de.name);
        uint16_t reclen = (uint16_t)((19 + nl + 1 + 7) & ~7u);
        memset(&d, 0, sizeof(d));
        d.ino = ino ? ino : 1; d.off = total + reclen; d.reclen = reclen;
        d.type = de.type == VT_DIR ? 4 : de.type == VT_DEV ? 2 : de.type == VT_LINK ? 10 : de.type == VT_FIFO ? 1 : de.type == VT_SOCK ? 12 : 8;       /* DT_* */
        memcpy(d.name, de.name, nl);
        if (copy_to_user(p, out, &d, reclen)) return -C3_EFAULT;
        out += reclen; left -= reclen; total += reclen;
    }
    return total ? total : (a[2] < sizeof(d) ? -C3_EINVAL : 0);
}
SYSCALL(SYS_getdents64, PERM_NONE, sys_getdents64);

static long sys_mkdirat(struct proc *p, const uint64_t *a)
{
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    long r = user_path_at(p, (int)a[0], a[1], abs, PERM_ACC_WRITE, PATH_MKDIR);
    if (!r) r = vfs_mkdir_mode(abs, (uint16_t)(a[2] & 01777 & ~022u));         /* less the umask, as openat */
    /* What is there already is said to be there, as on Linux, also in a folder one may not write (mkdir -p goes
     * down from "/"). Only to who may stat() it: a refusal must not tell what exists. */
    if (r == -C3_EACCES || r == -C3_EPERM) {
        struct vstat st;
        uint64_t ino = 0;
        if (!user_stat_at(p, (int)a[0], a[1], false, &st, &ino)) r = -C3_EEXIST;
        vfs_names_release();
    }
    return r;
}
SYSCALL(SYS_mkdirat, PERM_NONE, sys_mkdirat);

/* mknod(): a named pipe or an empty file. Devices and sockets cannot be made (EPERM). */
static long sys_mknodat(struct proc *p, const uint64_t *a)
{
    uint32_t mode = (uint32_t)a[2], type = mode & 0170000u;
    if (type && type != 0100000u && type != 0010000u) return -C3_EPERM;
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    long r = user_path_at(p, (int)a[0], a[1], abs, PERM_ACC_WRITE, PATH_CREATE | PATH_NOFOLLOW);
    if (r) return r;
    uint16_t bits = (uint16_t)(mode & 0777 & ~022u);                  /* less the umask, as openat */
    if (type == 0010000u) return vfs_mkfifo(abs, bits);
    int fd = vfs_create(abs, VO_WRITE | VO_CREAT | VO_EXCL, bits);
    return fd < 0 ? fd : vfs_close(fd);
}
SYSCALL(SYS_mknodat, PERM_NONE, sys_mknodat);

static long sys_unlinkat(struct proc *p, const uint64_t *a)
{
    if (a[2] & ~(uint64_t)AT_REMOVEDIR) return -C3_EINVAL;
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    long r = user_path_at(p, (int)a[0], a[1], abs, PERM_ACC_WRITE, PATH_NAME);
    return r ? r : vfs_remove_type(abs, a[2] & AT_REMOVEDIR ? VT_DIR : VT_FILE);
}
SYSCALL(SYS_unlinkat, PERM_NONE, sys_unlinkat);

static long rename_paths(struct proc *p, const uint64_t *a, char *from, char *to)
{
    const int dirfd[] = { (int)a[0], (int)a[2] };
    const uint64_t upath[] = { a[1], a[3] };
    char *const abs[] = { from, to };
    return user_paths(p, 2, dirfd, upath, abs, PERM_ACC_WRITE, PATH_NAME | PATH_CREATE);
}

/* rename() for renameat and renameat2, the paths already checked. A program in the sandbox cannot bring a file into
 * its data folder or take a second name of one out of it (docs/security/sandbox-design.md, "Second names of a file"): EXDEV,
 * on which mv and libraries copy instead. */
static long rename_by(struct proc *p, const char *from, const char *to, int flags)
{
    if (!p->is_system) {
        PATH_BUF(own);
        if (!own) return -C3_ENOMEM;
        vfs_names_hold();           /* no name changes between the check and the rename; the dispatcher releases */
        struct vstat st;
        if (sbx_own_dir(own, VPATH_MAX) > 0) {
            bool there = !vfs_stat(from, &st);
            if (!sbx_core_move_ok(from, to, own, there && st.type == VT_DIR, there ? st.nlink : 0)) return -C3_EXDEV;
        }
    }
    return vfs_rename2(from, to, flags);
}
static long sys_renameat(struct proc *p, const uint64_t *a)
{
    PATH_BUF(from);
    PATH_BUF(to);
    if (!from || !to) return -C3_ENOMEM;
    long r = rename_paths(p, a, from, to);
    return r ? r : rename_by(p, from, to, 0);
}
SYSCALL(SYS_renameat, PERM_NONE, sys_renameat);
static long sys_renameat2(struct proc *p, const uint64_t *a)
{
    if (a[4] & ~1ull) return -C3_EINVAL;                /* only RENAME_NOREPLACE (1) */
    PATH_BUF(from);
    PATH_BUF(to);
    if (!from || !to) return -C3_ENOMEM;
    long r = rename_paths(p, a, from, to);
    return r ? r : rename_by(p, from, to, a[4] ? VR_NOREPLACE : 0);
}
SYSCALL(SYS_renameat2, PERM_NONE, sys_renameat2);

/* linkat(olddirfd, oldpath, newdirfd, newpath, flags): a hard link (docs/system/links-design.md, section 6). A program in
 * the sandbox (installed or run by its path) links only inside its own data folder, where WebKit's disk cache keeps a second name for each
 * record: a path rule cannot see a second name, so a link anywhere else could carry a file out of a folder the
 * app was allowed into. AT_SYMLINK_FOLLOW is accepted and does nothing: a link itself is never linked. */
static long sys_linkat(struct proc *p, const uint64_t *a)
{
    if (a[4] & ~0x400ull) return -C3_EINVAL;
    PATH_BUF(from);
    PATH_BUF(to);
    if (!from || !to) return -C3_ENOMEM;
    long r = rename_paths(p, a, from, to);
    if (r) return r;
    if (!p->is_system) {
        PATH_BUF(own);
        if (!own) return -C3_ENOMEM;
        if (sbx_link_dir(own, VPATH_MAX) <= 0 || !sbx_core_link_ok(from, to, own)) return -C3_EPERM;
    }
    return vfs_link(from, to);
}
SYSCALL(SYS_linkat, PERM_NONE, sys_linkat);

/* symlinkat(target, dirfd, path): the target text is stored as given and gives nothing by itself: what opens the
 * link is checked at the file it leads to (docs/system/links-design.md). Making the name needs write permission there. */
static long sys_symlinkat(struct proc *p, const uint64_t *a)
{
    PATH_BUF(target);
    PATH_BUF(abs);
    if (!target || !abs) return -C3_ENOMEM;
    long r = strncpy_from_user(p, target, a[0], VPATH_MAX);
    if (r < 0) return r;
    if (!r) return -C3_ENOENT;                                  /* an empty target, as Linux */
    r = user_path_at(p, (int)a[1], a[2], abs, PERM_ACC_WRITE, PATH_CREATE | PATH_NOFOLLOW);
    return r ? r : vfs_symlink(target, abs);
}
SYSCALL(SYS_symlinkat, PERM_NONE, sys_symlinkat);

/* fchmodat2() takes flags: a link itself has no mode of its own to change (EOPNOTSUPP, as Linux) */
static long sys_fchmodat(struct proc *p, const uint64_t *a)
{
    if (a[3] & ~(uint64_t)AT_SYMLINK_NOFOLLOW) return -C3_EINVAL;
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    long r = user_path_at(p, (int)a[0], a[1], abs, PERM_ACC_WRITE, a[3] ? PATH_NOFOLLOW : 0);
    struct vstat st;
    if (!r && a[3] && !vfs_stat(abs, &st) && st.type == VT_LINK) r = -C3_EOPNOTSUPP;
    return r ? r : vfs_chmod(abs, (uint16_t)(a[2] & 07777));
}
static long sys_fchmodat_old(struct proc *p, const uint64_t *a)
{
    const uint64_t b[4] = { a[0], a[1], a[2], 0 };          /* no flags argument: whatever is there means nothing */
    return sys_fchmodat(p, b);
}
SYSCALL(SYS_fchmodat, PERM_NONE, sys_fchmodat_old);
SYSCALL(SYS_fchmodat2, PERM_NONE, sys_fchmodat);

long proc_fifo_change(struct proc *p, const struct pfd *f, const struct vfs_attr *a)
{
    const struct vfs_fifo key = fifo_key(f);
    PATH_BUF(abs);
    PATH_BUF(again);
    if (!abs || !again) return -C3_ENOMEM;
    for (int t = 0; t < MOVE_TRIES; t++) {
        if (vfs_fifo_path(key.dev, key.ino, abs)) return vfs_fifo_change(key.dev, key.ino, a);
        long r = path_allowed(p, abs, PERM_ACC_WRITE);
        if (r) return r;
        vfs_names_hold();                   /* as check_paths(): still the name that was checked, until it has been used */
        if (!vfs_fifo_path(key.dev, key.ino, again) && !strcmp(abs, again)) {
            if (a->mode >= 0) return vfs_chmod(abs, (uint16_t)a->mode);
            if (a->atime.nsec == VTIME_OMIT && a->mtime.nsec == VTIME_OMIT) return vfs_set_owner(abs, a->uid, a->gid);
            return vfs_utimens(abs, a->atime, a->mtime);
        }
        vfs_names_release();
    }
    return -C3_EAGAIN;
}

/* The file a descriptor has open. Through the descriptor where that serves (it works for a removed file); one
 * that was opened for reading, was passed on or has a folder is asked for by its name, with the permission a path
 * needs. What shared mappings wrote goes out first: written later, it would undo the time. */
static long utimens_fd(struct proc *p, int fd, struct vfs_time atime, struct vfs_time mtime)
{
    const struct pfd *f = proc_fd(p, fd);
    if (!f) return -C3_EBADF;
    if (fifo_is(f)) return proc_fifo_change(p, f, &(struct vfs_attr){ -1, -1, -1, atime, mtime });
    if (f->kind != PFD_FILE && f->kind != PFD_DIR) return -C3_EINVAL;
    int kfd = (int)(intptr_t)f->obj - 1;                        /* KFD(), defined above */
    struct vstat st;
    uint64_t ino = 0;
    if (f->flags & PFD_GIVEN) return -C3_EACCES;
    if (!vfs_fstat_ino(kfd, &st, &ino) && ino) proc_writeback_all(ino);
    if (f->kind == PFD_FILE && (f->flags & O_ACCMODE)) {
        int r = vfs_futimens(kfd, atime, mtime);
        if (r != -C3_EACCES) return r;
    }
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    long r = vfs_path(kfd, abs);
    if (!r) r = path_allowed(p, abs, PERM_ACC_WRITE);
    return r ? r : vfs_utimens(abs, atime, mtime);
}

long proc_utimens(struct proc *p, int dirfd, uint64_t upath, struct vfs_time atime, struct vfs_time mtime, int flags)
{
    if (flags & ~(AT_SYMLINK_NOFOLLOW | 0x1000 /* AT_EMPTY_PATH */)) return -C3_EINVAL;
    if (atime.nsec == VTIME_OMIT && mtime.nsec == VTIME_OMIT) return 0;
    char c = 0;
    if (!upath) return dirfd == AT_FDCWD ? -C3_EFAULT : utimens_fd(p, dirfd, atime, mtime);
    if ((flags & 0x1000) && !copy_from_user(p, &c, upath, 1) && !c && dirfd != AT_FDCWD)
        return utimens_fd(p, dirfd, atime, mtime);
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    long r = user_path_at(p, dirfd, upath, abs, PERM_ACC_WRITE, flags & AT_SYMLINK_NOFOLLOW ? PATH_NOFOLLOW : 0);
    if (r) return r;
    struct vstat st;
    uint64_t ino = 0;
    if (!vfs_stat_ino(abs, &st, &ino) && ino) proc_writeback_all(ino);
    return vfs_utimens(abs, atime, mtime);
}

/* utimensat(dirfd, path, times[2], flags): times NULL: both "now" */
static long sys_utimensat(struct proc *p, const uint64_t *a)
{
    struct { int64_t sec, nsec; } t[2] = { { 0, VTIME_NOW }, { 0, VTIME_NOW } };
    if (a[2] && copy_from_user(p, t, a[2], sizeof(t))) return -C3_EFAULT;
    for (int i = 0; i < 2; i++)
        if (t[i].nsec != VTIME_NOW && t[i].nsec != VTIME_OMIT && (t[i].nsec < 0 || t[i].nsec >= 1000000000))
            return -C3_EINVAL;
    return proc_utimens(p, (int)a[0], a[1], (struct vfs_time){ t[0].sec, (uint32_t)t[0].nsec },
                        (struct vfs_time){ t[1].sec, (uint32_t)t[1].nsec }, (int)a[3]);
}
SYSCALL(SYS_utimensat, PERM_NONE, sys_utimensat);

static long sys_fchownat(struct proc *p, const uint64_t *a)
{
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    int uid, gid;
    long r = proc_owner_ids(a[2], a[3], &uid, &gid);
    if (!r) r = user_path_at(p, (int)a[0], a[1], abs, PERM_ACC_WRITE, a[4] & AT_SYMLINK_NOFOLLOW ? PATH_NOFOLLOW : 0);
    return r ? r : vfs_set_owner(abs, uid, gid);
}
SYSCALL(SYS_fchownat, PERM_NONE, sys_fchownat);

/* /proc/self/exe is not a link of the file system: programs ask it to find themselves */
static long sys_readlinkat(struct proc *p, const uint64_t *a)
{
    PATH_BUF(path);
    PATH_BUF(abs);
    PATH_BUF(target);
    if (!path || !abs || !target) return -C3_ENOMEM;
    long r = strncpy_from_user(p, path, a[1], VPATH_MAX);
    if (r < 0) return r;
    if ((long)a[3] <= 0) return -C3_EINVAL;
    const char *to = p->exe, *rest;
    int fd = fd_of_path(path, &rest);
    if (fd >= 0 && !*rest) {                    /* where the file or folder of a descriptor is */
        const struct pfd *f = proc_fd(p, fd);
        if (!f) return -C3_ENOENT;
        if (f->kind == PFD_FILE || f->kind == PFD_DIR || f->kind == PFD_PASS) {
            r = vfs_path((int)(intptr_t)f->obj - 1, target);
            if (r) return r;
            /* a descriptor handed to a program does not tell it where a file it may not use lies */
            if (f->kind != PFD_PASS && !path_granted(p, target, PERM_ACC_READ)) return -C3_EACCES;
        } else ksnprintf(target, VPATH_MAX, "%s:[%d]", pipe_is(f) ? "pipe" : "anon_inode", fd);
        to = target;
    } else if (strcmp(path, "/proc/self/exe")) {
        r = user_path_at(p, (int)a[0], a[1], abs, PERM_ACC_READ, PATH_NOFOLLOW);
        if (!r) r = vfs_readlink(abs, target, VPATH_MAX);
        /* realpath() asks this of every folder of a path: a folder that may be stat'ed (stat_ancestor()) is
         * "no link", not "not yours" */
        struct vstat st;
        uint64_t ino;
        if (r == -C3_EACCES && !user_stat_at(p, (int)a[0], a[1], false, &st, &ino) && st.type == VT_DIR) r = -C3_EINVAL;
        vfs_names_release();                /* the path has been used, and user memory comes next */
        if (r < 0) return r;
        to = target;
    }
    size_t n = strlen(to);
    if (n > a[3]) n = a[3];                             /* cut, and not terminated, as Linux does */
    return copy_to_user(p, a[2], to, n) ? -C3_EFAULT : (long)n;
}
SYSCALL(SYS_readlinkat, PERM_NONE, sys_readlinkat);

/* C3_realpath (include/c3os_syscall.h): the path an open would use, for programs that must work beside it */
static long sys_realpath(struct proc *p, const uint64_t *a)
{
    if (a[3] & ~(uint64_t)C3_REALPATH_WRITE) return -C3_EINVAL;
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    long r = user_path(p, a[0], abs, a[3] & C3_REALPATH_WRITE ? PERM_ACC_WRITE : PERM_ACC_READ, 0);
    struct vstat st;
    if (!r) r = vfs_stat(abs, &st);         /* under /proc, /dev and /bin the walk asks about no entry */
    if (r) return r;
    size_t n = strlen(abs) + 1;
    if (n > a[2]) return -C3_ERANGE;
    return copy_to_user(p, a[1], abs, n) ? -C3_EFAULT : (long)n;
}
SYSCALL(C3_realpath, PERM_NONE, sys_realpath);

/* abs was checked: it becomes the working directory, of every thread */
static long change_dir(struct proc *p, const char *abs)
{
    long r = vfs_chdir(abs);
    if (!r && !proc_alone()) {                          /* the working directory is the process's */
        irq_state_t f = arch_irq_save();
        for (struct uthread *u = &p->first; u; u = u->next)
            if (u->task != current_task) strlcpy(u->task->cwd, current_task->cwd, sizeof(u->task->cwd));
        arch_irq_restore(f);
    }
    return r;
}

static long sys_chdir(struct proc *p, const uint64_t *a)
{
    PATH_BUF(path);
    PATH_BUF(abs);
    if (!path || !abs) return -C3_ENOMEM;
    long r = copy_path(p, path, a[0]);
    if (r) return r;
    if (written_folder(path, abs) && may_pass(p, abs)) return change_dir(p, abs);
    char *const paths[] = { path }, *const out[] = { abs };
    const int cwd = AT_FDCWD;
    r = check_paths(p, 1, &cwd, paths, out, PERM_ACC_READ, 0);
    return r ? r : change_dir(p, abs);
}
SYSCALL(SYS_chdir, PERM_NONE, sys_chdir);

/* The folder the descriptor has open, under the name it has now; the same question as for chdir() to that name */
static long sys_fchdir(struct proc *p, const uint64_t *a)
{
    const struct pfd *f = proc_fd(p, (int)a[0]);
    if (!f) return -C3_EBADF;
    if (f->kind != PFD_DIR && f->kind != PFD_PASS) return -C3_ENOTDIR;
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    long r = vfs_path((int)(intptr_t)f->obj - 1, abs);          /* KFD(), defined above */
    if (!r && !may_pass(p, abs))
        r = f->kind == PFD_PASS ? -C3_EACCES : path_allowed(p, abs, PERM_ACC_READ);
    return r ? r : change_dir(p, abs);
}
SYSCALL(SYS_fchdir, PERM_NONE, sys_fchdir);

static long sys_getcwd(struct proc *p, const uint64_t *a)
{
    size_t n = strlen(current_task->cwd) + 1;
    if (n > a[1]) return -C3_ERANGE;
    return copy_to_user(p, a[0], current_task->cwd, n) ? -C3_EFAULT : (long)n;
}
SYSCALL(SYS_getcwd, PERM_NONE, sys_getcwd);

static long sys_ftruncate(struct proc *p, const uint64_t *a)
{
    struct pfd *f = proc_fd(p, (int)a[0]);
    if (f && memfd_is(f)) return memfd_truncate(p, f->obj, a[1]);
    int k = file_kfd(p, (int)a[0]);
    return k < 0 ? k : vfs_truncate(k, a[1]);
}
SYSCALL(SYS_ftruncate, PERM_NONE, sys_ftruncate);

/* C3_show_in_files: Files is a system app without restrictions, so it is only given what the caller holds open and
 * may read itself right now: the caller names no path. Nobody is asked and nothing is logged, and every refusal
 * answers the same. Places a dropped file may not come from are not shown either. */
static long sys_show_in_files(struct proc *p, const uint64_t *a)
{
    const struct pfd *f = proc_fd(p, (int)a[0]);
    /* by the operations, not the kind: only a file or folder of the VFS has a path */
    if (!f || (f->ops != &file_ops && f->ops != &dir_ops)) return -C3_EACCES;
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    struct vstat st;
    if (vfs_path(KFD(f->obj), abs) ||           /* removed since, for one */
        !path_granted(p, abs, PERM_ACC_READ) || (!p->is_system && perm_drop_closed(p, abs)) || vfs_stat(abs, &st) ||
        (st.type != VT_DIR && st.type != VT_FILE))
        return -C3_EACCES;
    return win_files_show(abs) ? -C3_EACCES : 0;
}
SYSCALL(C3_show_in_files, PERM_NONE, sys_show_in_files);

/* fallocate(fd, mode, offset, len), mode 0 only: the file is at least offset + len bytes long afterwards, what was
 * in it stays and the new part reads as zeros. No blocks are set aside: the file system writes every change to new
 * blocks, so a later write can still find the volume full. */
static long sys_fallocate(struct proc *p, const uint64_t *a)
{
    struct pfd *f = proc_fd(p, (int)a[0]);
    int64_t off = (int64_t)a[2], len = (int64_t)a[3];
    if (!f) return -C3_EBADF;
    if (off < 0 || len <= 0) return -C3_EINVAL;
    if ((int)a[1]) return -C3_EOPNOTSUPP;
    if (len > INT64_MAX - off) return -C3_EFBIG;
    if (memfd_is(f)) return memfd_allocate(p, f->obj, (uint64_t)(off + len));
    if (f->kind == PFD_OTHER) return pipe_allocate_error(f);
    if (f->kind == PFD_TTY) return -C3_ENODEV;
    int k = file_kfd(p, (int)a[0]);
    return k < 0 ? k : vfs_allocate(k, (uint64_t)(off + len));
}
SYSCALL(SYS_fallocate, PERM_NONE, sys_fallocate);

static long sys_fsync(struct proc *p, const uint64_t *a)
{
    int k = file_kfd(p, (int)a[0]);
    if (k < 0) return proc_fd(p, (int)a[0]) ? 0 : k;
    /* what was written into the file through shared mappings, anybody's, belongs to it */
    struct vstat st;
    uint64_t ino = 0;
    int r = 0;
    if (!vfs_fstat_ino(k, &st, &ino) && ino) {
        proc_writeback_all(ino);
        r = pagecache_error_of(ino, vfs_wb_seen(k));
    }
    int f = vfs_fsync(k);
    if (!r && ino) r = pagecache_error_of(ino, vfs_wb_seen(k));     /* what was found while writing out */
    return r ? r : f;
}
SYSCALL(SYS_fsync, PERM_NONE, sys_fsync);
static long sys_fdatasync(struct proc *p, const uint64_t *a) { return sys_fsync(p, a); }
SYSCALL(SYS_fdatasync, PERM_NONE, sys_fdatasync);
static long sys_sync(struct proc *p, const uint64_t *a)
{
    proc_writeback_all(0);
    return vfs_sync();
}
SYSCALL(SYS_sync, PERM_NONE, sys_sync);

static long sys_statfs(struct proc *p, const uint64_t *a)
{
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    long r = user_path(p, a[0], abs, PERM_ACC_READ, 0);
    if (r) return r;
    uint32_t bs;
    uint64_t blocks, used;
    r = vfs_statfs_at(abs, &bs, &blocks, &used);
    if (r) return r;
    int64_t s[15];
    memset(s, 0, sizeof(s));
    s[0] = 0x0c305f5;  s[1] = bs; s[2] = (int64_t)blocks; s[3] = (int64_t)(blocks - used); s[4] = (int64_t)(blocks - used);
    s[8] = VNAME_MAX - 1; s[9] = bs;
    return copy_to_user(p, a[1], s, sizeof(s));
}
SYSCALL(SYS_statfs, PERM_NONE, sys_statfs);

/* newfd < 0: the lowest free descriptor from `lowest` on */
static long dup_to(struct proc *p, int oldfd, int newfd, int lowest)
{
    struct pfd *f = proc_fd(p, oldfd);
    if (!f) return -C3_EBADF;
    if (newfd < 0) {
        newfd = proc_fd_dup(p, f, lowest);              /* the same object: closed with its last descriptor */
        if (newfd < 0) return newfd;
        epoll_forget(p, newfd);
    } else {
        if (newfd >= p->fd_limit) return -C3_EBADF;
        if (newfd == oldfd) return newfd;
        if (!proc_fd_reserve(p, newfd)) return -C3_ENOMEM;
        epoll_forget(p, newfd);
        proc_fd_set(p, newfd, f);
        proc_slot(p, newfd)->flags &= ~PFD_CLOEXEC;
    }
    net_close_retry();                                  /* what the slot had may have been a socket */
    return newfd;
}
static long sys_dup(struct proc *p, const uint64_t *a)  { return dup_to(p, (int)a[0], -1, 0); }
static long sys_dup3(struct proc *p, const uint64_t *a)
{
    long fd = a[0] == a[1] ? -C3_EINVAL : a[1] >= PROC_FD_MAX ? -C3_EBADF : dup_to(p, (int)a[0], (int)a[1], 0);
    if (fd >= 0 && (a[2] & PFD_CLOEXEC)) proc_slot(p, fd)->flags |= PFD_CLOEXEC;
    return fd;
}
SYSCALL(SYS_dup, PERM_NONE, sys_dup);
SYSCALL(SYS_dup3, PERM_NONE, sys_dup3);

/* Switch a descriptor between blocking and non-blocking (F_SETFL, FIONBIO). The object is told when it has
 * a nonblock operation, and the flag changes in every descriptor of the same object: duplicates share their
 * status flags, as on Linux. */
static long set_nonblock(struct proc *p, struct pfd *f, bool on)
{
    long r = f->ops && f->ops->nonblock ? f->ops->nonblock(f->obj, on) : 0;
    if (r) return r;
    const struct fdops *ops = f->ops;
    void *obj = f->obj;
    for (int i = 0; i < p->fd_slots; i++) {
        struct pfd *d = proc_slot(p, i);
        if (d->kind != PFD_FREE && d->ops == ops && d->obj == obj)
            d->flags = (d->flags & ~(uint32_t)O_NONBLOCK) | (on ? O_NONBLOCK : 0);
    }
    return 0;
}

static long sys_fcntl(struct proc *p, const uint64_t *a)
{
    struct pfd *f = proc_fd(p, (int)a[0]);
    if (!f) return -C3_EBADF;
    switch (a[1]) {
    case 0:                                                 /* F_DUPFD */
        return a[2] >= p->fd_limit ? -C3_EINVAL : dup_to(p, (int)a[0], -1, (int)a[2]);
    case 1030: {                                            /* F_DUPFD_CLOEXEC */
        long fd = a[2] >= p->fd_limit ? -C3_EINVAL : dup_to(p, (int)a[0], -1, (int)a[2]);
        if (fd >= 0) proc_slot(p, fd)->flags |= PFD_CLOEXEC;
        return fd;
    }
    case 1: return (f->flags & PFD_CLOEXEC) != 0;           /* F_GETFD: FD_CLOEXEC is 1 */
    case 2:                                                 /* F_SETFD */
        if (a[2] & 1) proc_slot(p, (int)a[0])->flags |= PFD_CLOEXEC;
        else proc_slot(p, (int)a[0])->flags &= ~PFD_CLOEXEC;
        return 0;
    case 3:                                                 /* F_GETFL */
        return (f->kind == PFD_TTY ? 2 : (long)(f->flags & O_ACCMODE)) | (long)(f->flags & O_NONBLOCK);
    case 4: return set_nonblock(p, f, (a[2] & O_NONBLOCK) != 0);   /* F_SETFL: the one flag that can change */
    default: return memfd_is(f) ? memfd_fcntl(p, f->obj, (int)a[1], a[2]) : filelock_fcntl(p, (int)a[0], f, (int)a[1], a[2]);
    }
}
SYSCALL(SYS_fcntl, PERM_NONE, sys_fcntl);

static long sys_ioctl(struct proc *p, const uint64_t *a)
{
    struct pfd *f = proc_fd(p, (int)a[0]);
    if (!f) return -C3_EBADF;
    if (a[1] == 0x5421) {                                   /* FIONBIO: the same switch as F_SETFL, for every object */
        int on;
        if (copy_from_user(p, &on, a[2], sizeof(on))) return -C3_EFAULT;
        return set_nonblock(p, f, on != 0);
    }
    return f->ops && f->ops->ioctl ? f->ops->ioctl(f->obj, a[1], a[2], p) : -C3_ENOTTY;
}
SYSCALL(SYS_ioctl, PERM_NONE, sys_ioctl);

/* ---- memory ---- */
static long brk_locked(struct proc *p, uint64_t addr)
{
    /* the limit is checked before rounding up: a value near 2^64 would round to 0 and pass as "shrink to nothing" */
    uint64_t limit = p->mem->image_start < USER_BASE ? USER_LOW_END : USER_BRK_END;
    if (addr < p->mem->brk_start || addr > limit) return (long)p->mem->brk;
    uint64_t want = PAGE_ALIGN(addr);
    if (want > p->mem->brk) {
        struct vma *v = p->mem->brk > p->mem->brk_start ? vma_find(p, p->mem->brk - 1) : NULL;
        if (v) {
            if (vma_overlaps(p, v->end, want)) return (long)p->mem->brk;     /* something is in the way */
            v->end = want;
        } else if (!vma_add(p, p->mem->brk, want, VMA_ANON, MM_R | MM_W)) return (long)p->mem->brk;
    } else if (want < p->mem->brk && vma_remove(p, want, p->mem->brk)) return (long)p->mem->brk;
    p->mem->brk = want;
    return (long)p->mem->brk;
}

static long sys_brk(struct proc *p, const uint64_t *a)
{
    bool locked = proc_mm_lock(p);
    long r = brk_locked(p, a[0]);
    proc_mm_unlock(p, locked);
    return r;
}
SYSCALL(SYS_brk, PERM_NONE, sys_brk);

/* PROT_* of mmap() and mprotect(). Memory is not writable and executable at once (code_refused): asked for both,
 * the calls answer -EACCES, rather than grant one and let the program die later of the other. No bit at all is a guard. */
static int mm_prot(uint64_t prot)
{
    if (!(prot & 7)) return 0;
    return MM_R | ((prot & 2) ? MM_W : 0) | ((prot & 4) ? MM_X : 0);
}

#define L_MAP_FIXED            0x10
#define L_MAP_ANONYMOUS        0x20
#define L_MAP_FIXED_NOREPLACE  0x100000

/* Is [start, end) a range of the mmap area, without a window surface in it? (those have their own call) */
static bool mmap_range(struct proc *p, uint64_t start, uint64_t end)
{
    if ((start & (PAGE_SIZE - 1)) || start < USER_MMAP_BASE || end > USER_MMAP_END || end <= start) return false;
    for (int i = 0; i < p->mem->nvmas; i++)
        if (p->mem->vmas[i].kind != VMA_ANON && !p->mem->vmas[i].ops && p->mem->vmas[i].start < end && p->mem->vmas[i].end > start) return false;
    return true;
}

long proc_mmap_place(struct proc *p, uint64_t hint, uint64_t len, uint64_t flags)
{
    uint64_t at = hint;
    if (flags & (L_MAP_FIXED | L_MAP_FIXED_NOREPLACE)) {
        if (!mmap_range(p, at, at + len)) return -C3_EINVAL;
        if (flags & L_MAP_FIXED_NOREPLACE) {
            if (vma_overlaps(p, at, at + len)) return -C3_EEXIST;
        } else if (vma_remove(p, at, at + len)) return -C3_ENOMEM;
    } else if ((at & (PAGE_SIZE - 1)) || at < USER_MMAP_BASE || at > USER_MMAP_END - len || vma_overlaps(p, at, at + len))
        at = proc_mmap_find(p, len);                    /* the hint is only a wish */
    return at ? (long)at : -C3_ENOMEM;
}

/* Called with the memory lock. Memory of its own. Nothing is allocated for it:
 * pages, and the tables that map them, come with the first touch, so a reservation (MAP_NORESERVE or not) costs
 * one range, whatever its size, and counts neither in RSS nor against mem_max. */
static long mmap_locked(struct proc *p, uint64_t hint, uint64_t len, int prot, int flags)
{
    long at = proc_mmap_place(p, hint, len, (uint64_t)flags);
    if (at < 0) return at;
    return vma_add(p, (uint64_t)at, (uint64_t)at + len, VMA_ANON, prot) ? at : -C3_ENOMEM;
}

static long sys_mmap(struct proc *p, const uint64_t *a)
{
    /* checked before rounding up: a length near 2^64 would wrap around */
    if (!a[1] || a[1] > USER_MMAP_END - USER_MMAP_BASE) return -C3_EINVAL;
    if (code_refused(p, a[2])) return -C3_EACCES;           /* whatever is mapped */
    int flags = (int)a[3];
    uint64_t len = PAGE_ALIGN(a[1]);
    if (!(flags & L_MAP_ANONYMOUS)) {                       /* a file of the disk, or a memfd, or nothing */
        const struct pfd *f = proc_fd(p, (int)a[4]);
        if (!f) return -C3_EBADF;
        if (f->kind == PFD_OTHER && f->ops && f->ops->mmap)     /* an object with pages of its own (gpu.c) */
            return p->restrict_level ? -C3_EPERM : f->ops->mmap(f->obj, p, a, len);
        if (f->kind != PFD_FILE) return memfd_mmap(p, a, len);
        /* a restriction level maps no file, private or shared, also one it may read() (proc/restrict.c) */
        if (p->restrict_level) return -C3_EPERM;
        void *dev;
        const struct fdops *d = vfs_devfile(KFD(f->obj), &dev);
        if (d && d->mmap) return d->mmap(dev, p, a, len);       /* a device file that can be mapped */
        /* a shared mapping writes anywhere in the file: not through a descriptor that only appends */
        return filemap_mmap(p, a, len, KFD(f->obj), (f->flags & O_ACCMODE) != 0 && !(f->flags & O_APPEND));
    }
    bool locked = proc_mm_lock(p);
    long r = (a[2] & 4) && !code_may_generate(p) ? -C3_EACCES : mmap_locked(p, a[0], len, mm_prot(a[2]), flags);
    proc_mm_unlock(p, locked);
    return r;
}
SYSCALL(SYS_mmap, PERM_NONE, sys_mmap);

static long sys_munmap(struct proc *p, const uint64_t *a)
{
    uint64_t start = a[0], end = PAGE_ALIGN(a[0] + a[1]);
    bool locked = proc_mm_lock(p);
    long r = mmap_range(p, start, end) ? vma_remove(p, start, end) : -C3_EINVAL;
    proc_mm_unlock(p, locked);
    return r;
}
SYSCALL(SYS_munmap, PERM_NONE, sys_munmap);

/* mremap() of memory of its own: shrinks, or grows in place while the pages above are free. Moving is not offered:
 * ENOMEM, and the C library copies instead (musl's realloc). An address in no range is EFAULT, as on Linux: musl
 * finds the bottom of the main thread's stack that way, and Rust puts its stack overflow check below it. */
static long sys_mremap(struct proc *p, const uint64_t *a)
{
    enum { MAYMOVE = 1 };
    uint64_t start = a[0], end = PAGE_ALIGN(a[0] + a[1]), want = PAGE_ALIGN(a[0] + a[2]);
    if ((start & (PAGE_SIZE - 1)) || !a[1] || !a[2] || (a[3] & ~(uint64_t)MAYMOVE) || end < start || want < start)
        return -C3_EINVAL;
    bool locked = proc_mm_lock(p);
    struct vma *v = vma_find(p, start);
    long r = (long)start;
    if (!v || end > v->end) r = -C3_EFAULT;
    else if (want != end && (v->kind != VMA_ANON || v->ops || !mmap_range(p, start, want > end ? want : end)))
        r = want < end ? -C3_EINVAL : -C3_ENOMEM;
    else if (want < end) r = vma_remove(p, want, end) ? -C3_ENOMEM : r;
    else if (want > end) {
        if (v->end != end || vma_overlaps(p, end, want)) r = -C3_ENOMEM;
        else v->end = want;
    }
    proc_mm_unlock(p, locked);
    return r;
}
SYSCALL(SYS_mremap, PERM_NONE, sys_mremap);

/* The program's own segments (PT_GNU_RELRO): rights can only be taken away, as their pages may be the
 * read-only system image's */
static long protect_image(struct proc *p, uint64_t start, uint64_t end, int mp)
{
    if (end > p->mem->image_end || end < start) return -C3_EINVAL;
    for (int apply = 0; apply < 2; apply++)
        for (uint64_t va = start; va < end; va += PAGE_SIZE) {
            int have = 0;
            if (!mm_lookup(&p->mem->mm, va, &have)) return -C3_ENOMEM;
            if (mp & (MM_W | MM_X) & ~have) return -C3_EACCES;
            if (apply) mm_protect(&p->mem->mm, va, mp);
        }
    return 0;
}

static long sys_mprotect(struct proc *p, const uint64_t *a)
{
    uint64_t start = a[0], end = PAGE_ALIGN(a[0] + a[1]);
    int mp = mm_prot(a[2]);
    if ((start & (PAGE_SIZE - 1)) || end < start) return -C3_EINVAL;
    if (code_refused(p, a[2])) return -C3_EACCES;           /* whatever is mapped there */
    bool locked = proc_mm_lock(p);
    long r = memfd_protect_check(p, start, end, a[2]);
    /* a program that was copied in has no ranges for its segments (one that is mapped from its file has) */
    if (!r) r = start >= p->mem->image_start && start < p->mem->image_end && !vma_find(p, start) ? protect_image(p, start, end, mp)
                                                           : vma_protect(p, start, end, mp);
    proc_mm_unlock(p, locked);
    return r;
}
SYSCALL(SYS_mprotect, PERM_NONE, sys_mprotect);
static long sys_msync(struct proc *p, const uint64_t *a)
{
    enum { MS_ASYNC = 1, MS_INVALIDATE = 2, MS_SYNC = 4 };
    uint64_t start = a[0], end = PAGE_ALIGN(a[0] + a[1]), flags = a[2];
    if ((start & (PAGE_SIZE - 1)) || end < start || end > USER_TOP || (flags & ~(uint64_t)(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) ||
        ((flags & MS_ASYNC) && (flags & MS_SYNC))) return -C3_EINVAL;
    long r = start < end ? vma_sync(p, start, end) : 0;
    if (!r && (flags & MS_SYNC) && vfs_sync()) r = -C3_EIO;     /* on the disk, not only in the file system */
    return r;
}
SYSCALL(SYS_msync, PERM_NONE, sys_msync);

/* MADV_* of Linux. DONTNEED really gives the pages back, FREE does the same at once for anonymous memory, the
 * hints change nothing, and anything else is refused, so that a program does not rely on what did not happen. */
static long sys_madvise(struct proc *p, const uint64_t *a)
{
    enum { NORMAL = 0, RANDOM, SEQUENTIAL, WILLNEED, DONTNEED, FREE = 8, HUGEPAGE = 14, NOHUGEPAGE, DONTDUMP, DODUMP };
    uint64_t start = a[0], end = PAGE_ALIGN(a[0] + a[1]);
    int advice = (int)a[2];
    if ((start & (PAGE_SIZE - 1)) || end < start || end > USER_TOP) return -C3_EINVAL;
    if (advice <= WILLNEED || (advice >= HUGEPAGE && advice <= DODUMP)) return advice < 0 ? -C3_EINVAL : 0;
    if (advice != DONTNEED && advice != FREE) return -C3_EINVAL;
    if (start == end) return 0;
    bool locked = proc_mm_lock(p);
    long r = 0;
    const struct vma *v = vma_find(p, start);
    if (advice == FREE && v && v->kind != VMA_ANON) r = -C3_EINVAL;
    /* the segments of a program that was copied in have no range: what they held cannot be brought back */
    else if (v || start < p->mem->image_start || start >= p->mem->image_end) r = vma_discard(p, start, end);
    proc_mm_unlock(p, locked);
    return r;
}
SYSCALL(SYS_madvise, PERM_NONE, sys_madvise);

/* ---- process ---- */
/* exit() ends the calling thread, exit_group() the process (proc/thread.c) */
static long sys_exit(struct proc *p, const uint64_t *a) { proc_thread_exit(p, (int)a[0] & 0xff); }
SYSCALL(SYS_exit, PERM_NONE, sys_exit);
static long sys_exit_group(struct proc *p, const uint64_t *a) { proc_group_exit(p, (int)a[0] & 0xff, EXIT_NORMAL, 0); }
SYSCALL(SYS_exit_group, PERM_NONE, sys_exit_group);

static long sys_getpid(struct proc *p, const uint64_t *a)  { return p->pid; }
static long sys_getppid(struct proc *p, const uint64_t *a) { return task_home(current_task)->parent; }
static long sys_getuid(struct proc *p, const uint64_t *a)  { return current_task->uid; }
static long sys_getgid(struct proc *p, const uint64_t *a)  { return current_task->gid; }
SYSCALL(SYS_getpid, PERM_NONE, sys_getpid);
static long sys_gettid(struct proc *p, const uint64_t *a)  { return current_task->id; }
SYSCALL(SYS_gettid, PERM_NONE, sys_gettid);
static long sys_set_tid_address(struct proc *p, const uint64_t *a)
{
    uthread_current()->clear_tid = a[0];
    return current_task->id;
}
SYSCALL(SYS_set_tid_address, PERM_NONE, sys_set_tid_address);
static long sys_set_robust_list(struct proc *p, const uint64_t *a)
{
    if (a[1] != 24) return -C3_EINVAL;
    uthread_current()->robust_list = a[0];
    return 0;
}
SYSCALL(SYS_set_robust_list, PERM_NONE, sys_set_robust_list);
SYSCALL(SYS_getppid, PERM_NONE, sys_getppid);
SYSCALL(SYS_getuid, PERM_NONE, sys_getuid);
SYSCALL(SYS_geteuid, PERM_NONE, sys_getuid);
SYSCALL(SYS_getgid, PERM_NONE, sys_getgid);
SYSCALL(SYS_getegid, PERM_NONE, sys_getgid);

/* May this process end other tasks, and what became of the attempt */
static long kill_allowed(struct proc *p)
{
    return p->is_system ? 0 : perm_check(p, PERM_SYSTEM);
}

static long kill_result(int r)
{
    switch (r) {
    case 0:              return 0;
    case KILL_PROTECTED: return -C3_EBUSY;      /* an essential system task */
    case KILL_DENIED:    return -C3_EPERM;      /* another user's task */
    default:             return -C3_ESRCH;
    }
}

static long sys_task_kill_serial(struct proc *p, const uint64_t *a)
{
    long r = kill_allowed(p);
    return r < 0 ? r : kill_result(task_kill_serial((int)a[0], (uint32_t)a[1]));
}
SYSCALL(C3_task_kill_serial, PERM_NONE, sys_task_kill_serial);
static long sys_umask(struct proc *p, const uint64_t *a) { return 022; }
SYSCALL(SYS_umask, PERM_NONE, sys_umask);

static long sys_sched_yield(struct proc *p, const uint64_t *a) { task_yield(); return 0; }
SYSCALL(SYS_sched_yield, PERM_NONE, sys_sched_yield);

/* prlimit64(pid, resource, new, old). Only the caller's own limit of descriptors can be changed: the others
 * are what they are. */
static long sys_prlimit64(struct proc *p, const uint64_t *a)
{
    uint64_t was[2] = { p->fd_limit, p->fd_hard };
    if (a[1] == 7 && a[2]) {                                /* RLIMIT_NOFILE */
        uint64_t set[2];
        if (a[0] && a[0] != (uint64_t)p->pid) return -C3_EPERM;
        if (copy_from_user(p, set, a[2], sizeof(set))) return -C3_EFAULT;
        if (set[0] > set[1]) return -C3_EINVAL;
        if (set[1] > p->fd_hard) return -C3_EPERM;
        p->fd_limit = (uint16_t)set[0];
        p->fd_hard = (uint16_t)set[1];
    }
    if (!a[3]) return 0;
    uint64_t lim[2] = { ~0ull, ~0ull };
    if (a[1] == 3) lim[0] = lim[1] = USER_STACK_SIZE;       /* RLIMIT_STACK */
    if (a[1] == 7) { lim[0] = was[0]; lim[1] = was[1]; }    /* RLIMIT_NOFILE */
    return copy_to_user(p, a[3], lim, sizeof(lim));
}
SYSCALL(SYS_prlimit64, PERM_NONE, sys_prlimit64);
static long sys_getrlimit(struct proc *p, const uint64_t *a) { uint64_t b[4] = { 0, a[0], 0, a[1] }; return sys_prlimit64(p, b); }
SYSCALL(SYS_getrlimit, PERM_NONE, sys_getrlimit);

/* ---- time ---- */
/* Sleep until platform_time_us() reaches `end`, the hardware counter that processes read themselves.
 * Returns the microseconds that were not slept: 0, or what a signal cut off. */
static uint64_t sleep_until(uint64_t end)
{
    uint64_t unslept = 0;
    /* A sleep that a signal may end waits as ppoll() does, so that the sender can wake it */
    bool may_end = !proc_alone() || proc_current()->sig;
    if (may_end) poll_begin();
    for (uint64_t now; (now = platform_time_us()) < end; ) {
        if (may_end && signal_pending()) { unslept = end - now; break; }
        if (may_end) poll_sleep_until(end);
        else task_sleep_until(end);
    }
    if (may_end) poll_end();
    return unslept;
}

static long sys_nanosleep(struct proc *p, const uint64_t *a)
{
    int64_t ts[2];
    if (copy_from_user(p, ts, a[0], sizeof(ts))) return -C3_EFAULT;
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -C3_EINVAL;
    uint64_t s = (uint64_t)ts[0] < 1ull << 34 ? (uint64_t)ts[0] : 1ull << 34;   /* keeps the arithmetic in range */
    uint64_t left = sleep_until(platform_time_us() + s * 1000000 + (uint64_t)(ts[1] + 999) / 1000);
    if (!left) return 0;
    int64_t rem[2] = { (int64_t)(left / 1000000), (int64_t)(left % 1000000) * 1000 };
    if (a[1] && copy_to_user(p, a[1], rem, sizeof(rem))) return -C3_EFAULT;
    return -C3_EINTR;
}
SYSCALL(SYS_nanosleep, PERM_NONE, sys_nanosleep);

uint64_t proc_clock_us(uint64_t id)
{
    /* CLOCK_REALTIME, CLOCK_REALTIME_COARSE (glibc's time() on ARM64) and CLOCK_TAI (no offset set, as on a Linux
     * that nobody told one); everything else counts from boot */
    uint64_t rt = id == 0 || id == 5 || id == 11 ? time_now_us() : 0;
    return rt ? rt : platform_time_us();
}

static long sys_clock_gettime(struct proc *p, const uint64_t *a)
{
    uint64_t us = proc_clock_us(a[0]);
    int64_t ts[2] = { (int64_t)(us / 1000000), (int64_t)(us % 1000000) * 1000 };
    return copy_to_user(p, a[1], ts, sizeof(ts));
}
SYSCALL(SYS_clock_gettime, PERM_NONE, sys_clock_gettime);

static long sys_clock_getres(struct proc *p, const uint64_t *a)
{
    int64_t ts[2] = { 0, 1000 };
    return a[1] ? copy_to_user(p, a[1], ts, sizeof(ts)) : 0;
}
SYSCALL(SYS_clock_getres, PERM_NONE, sys_clock_getres);

static long sys_clock_nanosleep(struct proc *p, const uint64_t *a)
{
    if (a[1] & 1) {                                         /* TIMER_ABSTIME */
        int64_t ts[2];
        if (copy_from_user(p, ts, a[2], sizeof(ts))) return -C3_EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -C3_EINVAL;
        uint64_t now = proc_clock_us(a[0]), s = (uint64_t)ts[0] < 1ull << 34 ? (uint64_t)ts[0] : 1ull << 34;
        uint64_t until = s * 1000000 + ((uint64_t)ts[1] + 999) / 1000;
        return until > now && sleep_until(platform_time_us() + (until - now)) ? -C3_EINTR : 0;
    }
    return sys_nanosleep(p, a + 2);       /* the request, and where the rest goes */
}
SYSCALL(SYS_clock_nanosleep, PERM_NONE, sys_clock_nanosleep);

static long sys_gettimeofday(struct proc *p, const uint64_t *a)
{
    uint64_t us = proc_clock_us(0);
    int64_t tv[2] = { (int64_t)(us / 1000000), (int64_t)(us % 1000000) };
    return a[0] ? copy_to_user(p, a[0], tv, sizeof(tv)) : 0;
}
SYSCALL(SYS_gettimeofday, PERM_NONE, sys_gettimeofday);

/* ---- system information ---- */
static long sys_uname(struct proc *p, const uint64_t *a)
{
    char u[6][65];
    memset(u, 0, sizeof(u));
    strlcpy(u[0], "MeoOS", 65);
    strlcpy(u[1], "meoos", 65);
    strlcpy(u[2], C3OS_VERSION, 65);
    ksnprintf(u[3], 65, "#%s", os_build);
    strlcpy(u[4], ARCH_UNAME, 65);
    return copy_to_user(p, a[0], u, sizeof(u));
}
SYSCALL(SYS_uname, PERM_NONE, sys_uname);

static long sys_sysinfo(struct proc *p, const uint64_t *a)
{
    struct { int64_t uptime; uint64_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
             uint16_t procs, pad; uint64_t totalhigh, freehigh; uint32_t mem_unit; char f[4]; } si;
    size_t ht, hu, hb;
    uint32_t hn, pt, pf;
    memset(&si, 0, sizeof(si));
    heap_stats(&ht, &hu, &hb, &hn);
    page_stats(&pt, &pf);
    si.uptime = (int64_t)(platform_time_us() / 1000000);
    si.totalram = (uint64_t)ht + (uint64_t)pt * 1024;
    si.freeram = (uint64_t)(ht - hu) + (uint64_t)pf * 1024;
    si.mem_unit = 1;
    for (int i = 1; i < MAX_TASKS; i++) if (tasks[i].state != T_FREE && tasks[i].state != T_ENDED) si.procs++;
    return copy_to_user(p, a[0], &si, sizeof(si));
}
SYSCALL(SYS_sysinfo, PERM_NONE, sys_sysinfo);

/* getrandom(buf, n, flags): GRND_RANDOM and GRND_INSECURE read the same generator. Before the generator is
 * seeded the call waits, or returns -EAGAIN with GRND_NONBLOCK; it never hands out predictable bytes. */
enum { GRND_RANDOM = 2, GRND_INSECURE = 4 };              /* GRND_NONBLOCK: kernel.h */
static long sys_getrandom(struct proc *p, const uint64_t *a)
{
    uint8_t buf[64];
    if (a[2] & ~(uint64_t)(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE)) return -C3_EINVAL;
    if ((a[2] & GRND_NONBLOCK) && !random_seeded()) return -C3_EAGAIN;
    uint64_t n = a[1] > 4096 ? 4096 : a[1];
    for (uint64_t done = 0; done < n; ) {
        size_t chunk = n - done > sizeof(buf) ? sizeof(buf) : (size_t)(n - done);
        random_bytes(buf, chunk);
        if (copy_to_user(p, a[0] + done, buf, chunk)) return -C3_EFAULT;
        done += chunk;
    }
    return (long)n;
}
SYSCALL(SYS_getrandom, PERM_NONE, sys_getrandom);
