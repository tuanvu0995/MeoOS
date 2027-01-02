/* VFS: path handling, file descriptors, permissions, and routing between the file system on the disk
 * (fs/fsdrv.h), /proc, /dev, /bin and /system (read-only files of the kernel image: /system/packages) */
#include "vfs.h"
#include "pathbuf.h"
#include "vfs_locked.h"
#include "sysapp.h"
#include "ksync.h"
#include "flocks.h"
#include "fsnotify.h"
#include "rootdisk.h"
#include "fsdrv.h"
#include "realpath.h"
#include "shell.h"
#include "devfile.h"
#include "pagecache.h"
#include "fsd_wb.h"
#include "settings.h"
#include "page.h"
#include "c3os.h"
#include "pkg.h"
#include "igd_guard.h"
#include "clock.h"

#ifndef MAX_FDS
#define MAX_FDS     64          /* open files of all tasks and processes that need no further memory */
#endif

enum { M_DISK, M_PROC, M_DEV, M_BIN, M_SYS };
enum { K_FREE = 0, K_FILE, K_DIR, K_BUF, K_DEV, K_LIST };

struct vfile {
    uint8_t kind, mount;
    uint8_t mode;               /* VO_READ, VO_WRITE: what the open asked for and was allowed; checked by every call
                                   that reads or changes the file through the descriptor */
    uint8_t passwd;             /* open for writing on the user database */
    uint8_t code_place;         /* opened under vfs_code_path(): kept when the file is renamed or the entry shared */
    int16_t owner;              /* task that opened it; -1: held by several processes (vfs_share) */
    uint8_t shared;             /* holders beyond the first */
    bool     append;            /* K_FILE: opened with VO_APPEND */
    uint32_t wb_seen;           /* write-back errors of the file that fsync() of it has told */
    const struct devfile *df;   /* K_DEV, and the object of this open */
    void       *obj;
    void    *h;             /* K_FILE, K_DIR: the file system driver's handle */
    char    *buf;           /* K_BUF: contents */
    uint32_t len, pos;
    char    *path;          /* K_FILE, K_DIR: where it is now (kept up with renames), or NULL */
    uint32_t node;          /* K_FILE, K_DIR: the same for every open entry of one file, never 0 */
    bool     gone;          /* the entry was removed or replaced since */
    uint64_t vino;          /* a file or folder of /proc, /dev or /bin: its number (virtual_ino), else 0 */
};

/* The table of open files is in pieces of MAX_FDS entries: the first is here, further ones are made when the
 * ones there are all in use, and stay. So an entry never moves. The most there can be follows the RAM of the
 * machine: one open file for each FILE_RAM bytes. */
#define MORE_PIECES 63                  /* 4096 files with MAX_FDS 64 */
#define FILE_RAM    (128u << 10)
#define VOLUMES_DIR "/volumes"          /* where the volumes of other disks are mounted */
static struct vfile fds[MAX_FDS];
static struct vfile *more_fds[MORE_PIECES];
static int slots = MAX_FDS;             /* entries there are now; changed with interrupts masked */

static struct vfile *slot(int i) { return i < MAX_FDS ? &fds[i] : &more_fds[i / MAX_FDS - 1][i % MAX_FDS]; }

static int most_files(void)
{
    uint64_t n = platform_ram_bytes() / FILE_RAM;
    return n > MAX_FDS * (MORE_PIECES + 1) ? MAX_FDS * (MORE_PIECES + 1) : n < MAX_FDS ? MAX_FDS : (int)n;
}

/* One more piece; false: the machine's limit, or no memory */
static bool more_room(void)
{
    int have = slots;
    if (have + MAX_FDS > most_files()) return false;
    task_nokill_enter();                /* the piece is nobody's until it is in the table */
    struct vfile *piece = kmalloc_owner(MAX_FDS * sizeof(*piece), OWNER_KERNEL);
    if (piece) {
        memset(piece, 0, MAX_FDS * sizeof(*piece));
        irq_state_t f = arch_irq_save();
        bool mine = slots == have;              /* else another task has added it */
        if (mine) {
            more_fds[have / MAX_FDS - 1] = piece;
            slots = have + MAX_FDS;
        }
        arch_irq_restore(f);
        if (!mine) kfree(piece);
    }
    task_nokill_leave();
    return piece != NULL;
}

static uint32_t nodes;                  /* the last node given out; under the file system lock */
/* Held by a removal or rename, and by whoever resolves a path from a folder descriptor until it has used it:
 * the path cannot come to mean another folder in between. Taken before the file system lock, never after. */
static struct rmutex names = RMUTEX_INIT;
static sem_t fs_lock;
static const char *disk_problem;          /* why the disk is not used, in a few words for the screen */
static bool mounted;
static volatile bool mounting;          /* the mount task is at work */
static bool rolled_back;                /* fsd_failed() has been acted on */
static const struct blockdev *dev;

/* A task is never ended in the middle of a filesystem operation (task_nokill_enter): it would keep the lock
 * for ever and leave the file system half way through an update. Opening and closing are covered as a whole (see
 * vfs_open): between the driver call and the update of the descriptor table the two disagree, and the
 * clean-up of a task that ended right there would close a file twice or close one that was never opened. */
/* `names` is kept over fs_lock and longer, so its holder is raised too, from before it waits. The raises nest:
 * unlock() leaves a holder of `names` raised. */
static void names_lock(void)
{
    task_prio_raise();
    rmutex_lock(&names);
}
static void names_unlock(void)
{
    rmutex_unlock(&names);
    task_prio_restore();
}

static void lock(void)
{
    task_nokill_enter();
    task_prio_raise();                  /* a "cpu = low" service must not keep the others off (scheduler.md) */
    sem_wait(&fs_lock);
}
static void unlock(void)
{
    /* once: the driver keeps reading, from its last commit, and pages cached since then are newer than that */
    if (mounted && !rolled_back && fsd_failed()) {
        rolled_back = true;
        pagecache_stale(0);
    }
    if (mounted && fsd_broken()) {
        mounted = false;
        pagecache_unmounted();
        kprintf("[fs] the file system is out of service until the next boot; only /proc and /dev are available\n");
    }
    /* in turn: a task that locks again at once (writing and syncing in a loop) must not get ahead of those who wait,
     * which an idle core does not run soon enough */
    sem_pass(&fs_lock);
    task_prio_restore();
    task_nokill_leave();
}

/* ---- ownership and permissions ---- */
/* want: 4 = read, 2 = write, 1 = execute/search. root may do anything. */
static bool may(const struct fsd_info *m, int want)
{
    const struct task *t = current_task;
    if (!t->uid) return true;
    int shift = t->uid == m->uid ? 6 : t->gid == m->gid ? 3 : 0;
    return ((m->mode >> shift) & want) == want;
}

/* ---- generations (vfs.h) ---- */
static volatile uint32_t passwd_generation, tree_generation;

uint32_t vfs_passwd_generation(void) { return passwd_generation; }
uint32_t vfs_tree_generation(void) { return tree_generation; }

/* ---- where open files and folders are ---- */
static bool below(const char *path, const char *dir, size_t n) { return !strncmp(path, dir, n) && (!path[n] || path[n] == '/'); }

/* head and tail as one path, in memory of its own size; NULL without memory */
static char *copy_path(const char *head, const char *tail)
{
    size_t n = strlen(head) + strlen(tail) + 1;
    char *p = kmalloc_owner(n, OWNER_KERNEL);
    if (p) ksnprintf(p, n, "%s%s", head, tail);
    return p;
}

/* Fill in path and node of a fresh entry. File system lock held. Without memory the entry has neither: it can
 * be used, but not locked and not named from. */
static void name_entry(struct vfile *v, const char *abs)
{
    v->path = copy_path(abs, "");
    if (!v->path) return;
    for (int i = 0; i < slots && !v->node; i++) {
        const struct vfile *o = slot(i);
        if (o != v && o->path && !o->gone && !strcmp(o->path, abs)) v->node = o->node;
    }
    if (!v->node) v->node = ++nodes ? nodes : ++nodes;
}

/* A path at or below 'from' (n bytes) as it is after the move to 'to'; NULL: removed, or without memory */
static char *moved_path(const char *path, size_t n, const char *to)
{
    return to && strlen(to) + strlen(path + n) < VPATH_MAX ? copy_path(to, path + n) : NULL;
}

static void fifos_moved(const char *from, const char *to);

/* 'from' was renamed to 'to', or removed (to NULL): done, not about to be. File system lock held. */
static void entries_moved(const char *from, const char *to, bool dir)
{
    if (to && !strcmp(from, to)) return;            /* a rename to itself: nothing happened */
    fsn_moved(from, to, dir);
    size_t n = strlen(from), m = to ? strlen(to) : 0;
    for (int i = 0; to && i < slots; i++) {         /* what 'to' replaced is no longer there */
        struct vfile *v = slot(i);
        if (v->path && below(v->path, to, m) && !below(v->path, from, n)) v->gone = true;
    }
    for (int i = 0; i < slots; i++) {
        struct vfile *v = slot(i);
        if (!v->path || v->gone || !below(v->path, from, n)) continue;
        /* without memory the entry is left as one that is no longer there: it can be used, not named from */
        char *now = moved_path(v->path, n, to);
        if (!now) { v->gone = true; continue; }
        kfree(v->path);
        v->path = now;
    }
    fifos_moved(from, to);
}

/* What a report about an entry says of it: asked before the entry goes, and only while somebody watches */
static bool is_folder(const char *abs)
{
    struct fsd_info info;
    return fsn_watches && !fsd_stat(abs, &info) && info.dir;
}

static bool holds_passwd(const char *abs) { return !strcmp(abs, "/etc/passwd") || !strcmp(abs, "/etc"); }

/* An entry is about to be removed or renamed (to 'other', or NULL) */
static void entry_goes(const char *abs, const char *other)
{
    tree_generation++;
    if (holds_passwd(abs) || (other && holds_passwd(other))) passwd_generation++;
}

/* Search permission on every directory leading to abs */
static int walk(char *abs)
{
    if (!current_task->uid) return 0;
    for (char *p = abs + 1; *p; p++) {
        if (*p != '/') continue;
        struct fsd_info info;
        *p = 0;
        int r = fsd_stat(abs, &info);
        if (!r && !info.dir) r = VE_NOTDIR;
        if (!r && !may(&info, 1)) r = VE_ACCES;
        *p = '/';
        if (r) return r;
    }
    return 0;
}

static int parent_meta(char *abs, struct fsd_info *m)
{
    char *slash = strrchr(abs, '/');
    if (slash == abs) return fsd_stat("/", m);
    *slash = 0;
    int r = fsd_stat(abs, m);
    *slash = '/';
    return r;
}

/* The number of the file a path names, 0: none (call locked). For the page cache, before the name goes. */
static uint64_t ino_of(const char *abs)
{
    struct fsd_info info;
    return fsd_stat(abs, &info) || info.dir ? 0 : info.ino;
}

bool vfs_code_path(const char *abs)
{
    static const char *const places[] = { "/data/apps/", "/data/codecs/", "/lib/", "/lib64/", "/usr/lib/" };     /* the slash ends the name */
    for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++)
        if (!strncmp(abs, places[i], strlen(places[i]))) return true;
    return false;
}

static uint8_t type_of(const struct fsd_info *m)
{
    return m->dir ? VT_DIR : m->link ? VT_LINK : m->fifo ? VT_FIFO : m->sock ? VT_SOCK : VT_FILE;
}

/* What stat() says about a file of the disk */
static void stat_of(const struct fsd_info *m, struct vstat *st)
{
    memset(st, 0, sizeof(*st));
    st->type = type_of(m);
    st->size = m->size;
    st->uid = m->uid; st->gid = m->gid; st->mode = m->mode;
    st->atime = m->atime; st->mtime = m->mtime; st->ctime = m->ctime;
    st->nlink = m->nlink;
}

/* ---- named pipes (vfs.h) ----
 * The driver keeps no handle for an open pipe. So what fstat() says is kept here, from the last change made to
 * the file, and the volume is kept mounted, so that its number cannot come to mean a file of another one.
 * Committed numbers of SenFS are never reused. Everything here is under the file system lock. */
#define FIFO_DEV 1                      /* the numbers are already unique across the mounted volumes */
static struct fifo_use {
    struct fifo_use *next;
    uint64_t ino;
    uint32_t opens;
    const char *volume;                 /* its mount point: the driver's, valid while mounted */
    char *path;                         /* a name it has now; NULL: none is known */
    struct vstat st;
} *fifos;

static struct fifo_use **fifo_find(uint64_t ino)
{
    struct fifo_use **at = &fifos;
    while (*at && (*at)->ino != ino) at = &(*at)->next;
    return at;
}

static int fifo_hold(const char *abs, const struct fsd_info *m)
{
    struct fifo_use *u = *fifo_find(m->ino);
    if (!u) {
        u = kmalloc_owner(sizeof(*u), OWNER_KERNEL);
        if (!u) return VE_NOMEM;
        *u = (struct fifo_use){ .next = fifos, .ino = m->ino, .volume = fsd_mount_point(abs) };
        fifos = u;
    }
    u->opens++;
    if (!u->path) u->path = copy_path(abs, "");
    stat_of(m, &u->st);
    return 0;
}

/* entries_moved() for the open pipes */
static void fifos_moved(const char *from, const char *to)
{
    size_t n = strlen(from);
    for (struct fifo_use *u = fifos; u; u = u->next) {
        if (!u->path) continue;
        bool moved = below(u->path, from, n);
        if (!moved && !(to && below(u->path, to, strlen(to)))) continue;    /* else it was moved, or replaced */
        char *now = moved ? moved_path(u->path, n, to) : NULL;
        kfree(u->path);
        u->path = now;
    }
}

/* The owner, mode, times or names of the file at abs may have changed */
static void fifo_refresh(const char *abs)
{
    struct fsd_info m;
    if (!fifos || fsd_stat(abs, &m) || !m.fifo) return;
    struct fifo_use *u = *fifo_find(m.ino);
    if (!u) return;
    stat_of(&m, &u->st);
    if (!u->path) u->path = copy_path(abs, "");
}

/* The file with this number lost a name */
static void fifo_unnamed(uint64_t ino)
{
    struct fifo_use *u = *fifo_find(ino);
    if (u && u->st.nlink) u->st.nlink--;
}

void vfs_fifo_put(uint32_t dev, uint64_t ino)
{
    lock();
    struct fifo_use **at = fifo_find(ino), *u = *at;
    if (dev == FIFO_DEV && u && !--u->opens) {
        *at = u->next;
        kfree(u->path);
        kfree(u);
    }
    unlock();
}

#ifdef C3_TESTS
int vfs_fifo_counted(void)
{
    int n = 0;
    lock();
    for (const struct fifo_use *u = fifos; u; u = u->next) n += (int)u->opens;
    unlock();
    return n;
}
#endif

int vfs_fifo_stat(uint32_t dev, uint64_t ino, struct vstat *st)
{
    lock();
    const struct fifo_use *u = *fifo_find(ino);
    int r = dev == FIFO_DEV && u ? 0 : VE_NOENT;
    if (!r) *st = u->st;
    unlock();
    return r;
}

int vfs_fifo_path(uint32_t dev, uint64_t ino, char *out)
{
    lock();
    const struct fifo_use *u = *fifo_find(ino);
    int r = dev == FIFO_DEV && u && u->path ? 0 : VE_NOENT;
    if (!r) strlcpy(out, u->path, VPATH_MAX);
    unlock();
    return r;
}

/* ---- paths ---- */
static int push_components(const char *in, char *out)
{
    size_t len = strlen(out);
    while (*in) {
        while (*in == '/') in++;
        size_t n = strcspn(in, "/");
        if (!n) break;
        if (n == 1 && in[0] == '.') {
            /* stay */
        } else if (n == 2 && in[0] == '.' && in[1] == '.') {
            while (len && out[len - 1] != '/') len--;
            if (len) len--;
            out[len] = 0;
        } else {
            if (n >= VNAME_MAX || len + 1 + n >= VPATH_MAX) return VE_NAMETOOLONG;
            out[len++] = '/';
            memcpy(out + len, in, n);
            len += n;
            out[len] = 0;
        }
        in += n;
    }
    return 0;
}

int vfs_resolve(const char *path, char *out)
{
    int r = 0;
    out[0] = 0;
    if (path[0] != '/') r = push_components(current_task->cwd, out);
    if (!r) r = push_components(path, out);
    if (!r && !out[0]) { out[0] = '/'; out[1] = 0; }
    return r;
}

/* ---- /system: the folder "packages" and in it the packages of the image (pkg_shipped) ---- */
#define SYS_PACKAGES "packages"

/* sub is a path inside /system: "" and "packages" are its folders */
static bool sys_is_dir(const char *sub) { return !*sub || !strcmp(sub, SYS_PACKAGES); }

static const struct pkg_shipped *sys_file(const char *sub)
{
    size_t n = sizeof(SYS_PACKAGES);                            /* "packages/" */
    if (strncmp(sub, SYS_PACKAGES "/", n)) return NULL;
    for (const struct pkg_shipped *p = pkg_shipped; p->file; p++)
        if (!strcmp(p->file, sub + n)) return p;
    return NULL;
}

/* Which filesystem serves this absolute path; *sub is the name inside /proc, /dev, /bin or /system */
static int route(const char *abs, const char **sub)
{
    if (!strncmp(abs, "/proc", 5) && (abs[5] == 0 || abs[5] == '/')) { *sub = abs[5] ? abs + 6 : ""; return M_PROC; }
    if (!strncmp(abs, "/dev", 4) && (abs[4] == 0 || abs[4] == '/')) { *sub = abs[4] ? abs + 5 : ""; return M_DEV; }
    if (!strncmp(abs, "/bin", 4) && (abs[4] == 0 || abs[4] == '/')) { *sub = abs[4] ? abs + 5 : ""; return M_BIN; }
    if (!strncmp(abs, "/system", 7) && (abs[7] == 0 || abs[7] == '/')) { *sub = abs[7] ? abs + 8 : ""; return M_SYS; }
    *sub = abs;
    return M_DISK;
}

/* ---- vfs_realpath(): what realpath.c asks ---- */
static int rp_stat(void *ctx, const char *abs, struct rp_node *out)
{
    struct fsd_info info;
    if (!mounted) {                                 /* the virtual trees are there without a disk */
        if (abs[1]) return VE_IO;
        *out = (struct rp_node){ VT_DIR, 0, 0, 0755 };
        return 0;
    }
    int r = fsd_stat(abs, &info);
    if (!r) *out = (struct rp_node){ type_of(&info), info.uid, info.gid, info.mode };
    return r;
}

static int rp_readlink(void *ctx, const char *abs, char *buf, size_t cap) { return fsd_readlink(abs, buf, cap); }

static bool rp_may_search(void *ctx, const struct rp_node *dir)
{
    struct fsd_info m = { .uid = dir->uid, .gid = dir->gid, .mode = dir->mode };
    return may(&m, 1);
}

static bool rp_virtual(void *ctx, const char *abs)
{
    const char *sub;
    return route(abs, &sub) != M_DISK;
}

bool vfs_plain_path(const char *cwd, const char *path, char *out)
{
    bool want_dir;
    const char *sub;
    return rp_plain(cwd, path, out, &want_dir) && !want_dir && mounted && route(out, &sub) == M_DISK;
}

int vfs_realpath(const char *cwd, const char *path, unsigned flags, const struct vfs_closed *closed, char *out,
                 struct vfs_resolved *res)
{
    bool want_dir;
    const char *sub;
    *res = (struct vfs_resolved){ 0, false };
    /* Nearly every path has no link: one lookup shows it (rp_plain). Who calls goes on to an operation of the
     * VFS, which asks for the search permission along the way. */
    if (rp_plain(cwd, path, out, &want_dir) && route(out, &sub) == M_DISK && mounted) {
        struct fsd_info info;
        lock();
        int r = fsd_stat(out, &info);
        unlock();
        if (!r && !info.link && (info.dir || !(want_dir || (flags & VFS_WANT_DIR)))) {
            res->resolved = (uint16_t)strlen(out);
            return 0;
        }
    }
    struct rp_work *work = kmalloc(sizeof(*work));
    out[0] = 0;
    if (!work) return VE_NOMEM;
    struct rp_ops ops = { rp_stat, rp_readlink, rp_may_search, rp_virtual, current_task->uid, NULL };
    lock();
    int r = rp_resolve(&ops, cwd, path, flags, closed, work, out, res);
    unlock();
    kfree(work);
    return r;
}

static int take_slot(int kind)
{
    int fd = VE_MFILE;
    irq_state_t f = arch_irq_save();
    for (int i = 0; i < slots; i++) {
        struct vfile *v = slot(i);
        if (v->kind == K_FREE) {
            memset(v, 0, sizeof(*v));
            v->kind = (uint8_t)kind;
            /* a thread of a process opens for the process; a kernel thread's files still close when it ends */
            v->owner = (int16_t)((current_task->flags & TF_THREAD) ? current_task->app : current_task->id);
            fd = i;
            break;
        }
    }
    arch_irq_restore(f);
    return fd;
}

static int fd_alloc(int kind)
{
    for (;;) {
        int fd = take_slot(kind);
        if (fd != VE_MFILE || !more_room()) return fd;
    }
}

/* What an open with these flags may do with its descriptor: with neither bit, it reads */
static uint8_t open_mode(int flags)
{
    return (uint8_t)((flags & VO_WRITE) | ((flags & VO_READ) || !(flags & VO_WRITE) ? VO_READ : 0));
}

static struct vfile *fd_get(int fd)
{
    if (fd < 0 || fd >= slots || slot(fd)->kind == K_FREE) return NULL;
    return slot(fd);
}

uint32_t *vfs_wb_seen(int fd)
{
    struct vfile *v = fd_get(fd);
    return v ? &v->wb_seen : NULL;
}

bool vfs_code_file(int fd)
{
    const struct vfile *v = fd_get(fd);
    return v && v->kind == K_FILE && v->code_place;
}

/* ---- public API ---- */
void vfs_fs_failed(void)
{
    mounted = false;
    mounting = false;
    pagecache_unmounted();
    kprintf("[fs] the file system is out of service until the next boot; only /proc and /dev are available\n");
    unlock();
    task_exit();
}

/* After a successful fsd_mount or fsd_format */
static void mount_done(void)
{
    disk_problem = NULL;
    /* Make sure the standard layout exists on every boot: the first boot may have been cut short */
    static const struct { const char *path; uint16_t mode; } dirs[] = {
        { "/bin", 0755 }, { "/dev", 0755 }, { "/etc", 0755 }, { "/home", 0755 }, { "/proc", 0555 },
        { "/root", 0700 }, { "/system", 0555 }, { "/tmp", 01777 }, { "/var", 0755 },
        { VOLUMES_DIR, 0755 },          /* there from the start, so that it can be watched for disks */
    };
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
        fsd_mkdir(dirs[i].path, &(struct fsd_new){ 0, 0, dirs[i].mode });   /* VE_EXIST is fine */
    mounted = true;
    rolled_back = false;
    /* now and not when the setting is switched on: a fixed cost of the system, not one of whatever runs then */
    if (fsd_wb_attach && !pagecache_wb_prepare()) kprintf("[fs] no memory for write-back: it stays off\n");
    uint32_t bs = 0; uint64_t blocks = 0, used = 0;
    fsd_statfs("/", &bs, &blocks, &used);
    kprintf("[fs] %s mounted on /, %u of %u blocks used\n", fsd_name, (unsigned)used, (unsigned)blocks);
}

void vfs_init(void)
{
    sem_init(&fs_lock, 1);
    dev = platform_rootdev();
    if (!dev) kprintf("[fs] no storage on this platform, only /proc and /dev are available\n");
}

/* 1 = blank (include/rootdisk.h), 0 = not, negative = a VE_* error */
static int is_blank(void)
{
    void *buf = kmalloc_owner(ROOTDISK_BUF, OWNER_KERNEL);
    if (!buf) return VE_NOMEM;
    int r = disk_is_blank(dev, buf);
    kfree(buf);
    return r < 0 ? VE_IO : r;
}

static void mount_task(void *arg)
{
    (void)arg;
    lock();
    if ((dev->flags & BLK_WRITE_CACHE) && (dev->flags & BLK_NO_FLUSH))
        kprintf("[fs] this disk cannot flush its write cache: recent changes may be lost on a power cut\n");
    disk_problem = "Data disk is damaged";   /* stays also if the driver ends this task (vfs_fs_failed) */
    int r = fsd_mount(dev);
    if (r == FSD_NONE) {
        int blank = is_blank();
        if (blank == 1 && (dev->flags & BLK_KEEP_BLANK)) {
            /* The data of a boot stick is formatted when the stick is written (docs/system/stick-layout.md): a blank
             * one has lost it or never got it, and an empty file system would hide which of the two */
            kprintf("[fs] the data partition is blank. It was NOT formatted and is not used: only /proc and /dev are\n"
                    "[fs] available. Write the stick again, or format it with: mkfs --erase-disk\n");
            disk_problem = "Data disk is blank";
            r = FSD_NONE;
        } else if (blank == 1) {
            kprintf("[fs] blank disk, formatting %u MB as %s\n", (unsigned)(dev->sectors * dev->sector_size >> 20), fsd_name);
            r = fsd_format(dev);
        } else if (blank == 0) {
            /* Never erase what we do not understand: it may be somebody's data (a disk from another build) */
            kprintf("[fs] the disk holds data that is not a usable %s file system. It was NOT changed and is not used:\n"
                    "[fs] only /proc and /dev are available.\n", fsd_name);
            disk_problem = "Data disk is not recognised";
            r = FSD_NONE;
        } else r = blank;
    }
    if (r == VE_IO) disk_problem = "Data disk cannot be read";
    else if (r == -95) disk_problem = "Data disk is from a newer MeoOS";    /* -ENOTSUP */
    if (r < 0) kprintf("[fs] cannot mount the %s file system (%d); the disk was not changed and is not used\n", fsd_name, r);
    else if (r == 0) mount_done();
    mounting = false;
    unlock();
    task_exit();
}

#define FLUSH_PERIOD_MS 5000
static void flush_task(void *arg)
{
    (void)arg;
    static bool delay;
    uint32_t committed = 0;                                     /* when the driver was last given its turn */
    for (;;) {
        /* sooner when memory runs short and dirty pages can be written out to free it */
        page_low_wait(delay && pagecache_wb_dirty(), FLUSH_PERIOD_MS);
        delay = setting_get_int("fs.writeback", 0);             /* not under the lock: settings are a file */
        static char off[256];                                   /* volumes that are not to delay */
        if (setting_get_str("fs.writeback.off", off, sizeof(off)) < 0) off[0] = 0;
        if (igd_guard_writes_held()) continue;
        lock();
        if (mounted) pagecache_wb_set(delay, off);
        /* what waits, one run per hold of the lock, so that others get in between; what comes meanwhile waits */
        for (uint32_t left = pagecache_wb_dirty(), n; left && (n = pagecache_wb_step()); left -= n < left ? n : left) {
            unlock();
            lock();
        }
        /* An early wake only writes out: commits stay a period apart (less the pause, which a wait may end short by) */
        bool commit = millis() - committed >= FLUSH_PERIOD_MS - PAGE_LOW_PAUSE_MS;
        if (commit) committed = millis();
        /* One hold of the lock for each volume, the system root (0) first: the others wait for a slow drive only
         * during its own commit. Only the number is kept between two holds; the driver looks at what is there now. */
        for (unsigned i = 0;;) {
            if (commit && mounted) {
                fsd_periodic(i);
                if (!i) pagecache_trim();
            }
            unlock();
            if (!commit || ++i > VFS_VOLUMES_MAX || igd_guard_writes_held()) break;
            lock();
        }
    }
}

/* Mount the disk's file system; called once by the init task, before anything uses files. The work is done
 * in a task of its own: if the driver finds its state broken while reading a damaged disk (vfs_fs_failed),
 * only that task ends and the system starts without the file system. */
void vfs_mount_root(void)
{
    /* Said on the login screen: without it the system would look like a first start */
    if (!dev) { disk_problem = "Data disk not found"; return; }
    mounting = true;
    if (task_create("mount", mount_task, NULL, 32768, 3, &console_tty) < 0) { mounting = false; kprintf("[fs] cannot start the mount task\n"); return; }
    while (mounting) task_sleep(5);
    /* also when nothing was mounted: the disk can still be formatted later */
    int flush = task_create("fsflush", flush_task, NULL, 8192, 3, &console_tty);
    if (flush < 0) kprintf("[fs] cannot start the flush task\n");
    task_mark_essential(flush);
}

const char *vfs_disk_problem(void) { return mounted ? NULL : disk_problem; }

/* Does the unmounted disk hold something that somebody may want back? Says what. A disk that cannot be read
 * counts: nobody knows what is on it. */
static bool holds_volume(char *what, size_t n)
{
    int r = fsd_identify(dev, what, n);
    if (r > 0) return true;
    uint8_t *b = kmalloc_owner(8192, OWNER_KERNEL);
    bool found = true;
    if (r < 0 || !b || blk_read_bytes(dev, 0, b, 8192)) strlcpy(what, "data that cannot be read", n);
    else if (!memcmp(b, "SenFS sb", 8)) strlcpy(what, "a SenFS volume", n);              /* littlefs builds */
    else if (!memcmp(b + 8, "littlefs", 8) || !memcmp(b + 4096 + 8, "littlefs", 8)) strlcpy(what, "a littlefs volume", n);
    else found = false;
    kfree(b);
    return found;
}

/* The explicit choice to erase a disk that vfs_init left alone. Root only; never on a mounted file system, and
 * a volume that is recognised only with lose_volume (else VE_NOTEMPTY, and `found` says what it is). */
int vfs_format_disk(bool lose_volume, char *found, size_t n)
{
    if (current_task->uid) return VE_ACCES;
    if (!dev) return VE_IO;
    if (mounted) return VE_EXIST;
    lock();
    if (!lose_volume && holds_volume(found, n)) {
        unlock();
        return VE_NOTEMPTY;
    }
    kprintf("[fs] erasing the disk on request: formatting %u MB as %s\n", (unsigned)(dev->sectors * dev->sector_size >> 20), fsd_name);
    int r = fsd_format(dev);
    if (!r) mount_done();
    unlock();
    return r;
}

int vfs_chdir(const char *path)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    struct vstat st;
    int r = vfs_resolve(path, abs);
    if (r) return r;
    r = vfs_stat(abs, &st);
    if (r) return r;
    if (st.type != VT_DIR) return VE_NOTDIR;
    struct fsd_info m = { .uid = st.uid, .gid = st.gid, .mode = st.mode };
    if (!may(&m, 1)) return VE_ACCES;
    strlcpy(current_task->cwd, abs, sizeof(current_task->cwd));
    return 0;
}

/* The numbers of /proc, /dev and /bin: the folder has its mount in the top byte, above any number of the disk,
 * and 1 below; an entry has its place in the listing plus 2. */
static uint64_t virtual_ino_at(int m, uint32_t index) { return ((uint64_t)m << 56) | (index + 2u); }

static uint64_t virtual_ino(int m, const char *sub)
{
    if (!*sub) return ((uint64_t)m << 56) | 1u;
    if (m == M_PROC) return virtual_ino_at(m, (uint32_t)proc_find(sub));
    if (m == M_SYS) {                   /* "packages" is the first entry of /system, its files follow it */
        const struct pkg_shipped *p = sys_file(sub);
        return virtual_ino_at(m, p ? (uint32_t)(p - pkg_shipped) + 1 : 0);
    }
    uint32_t i = 0;
    if (m == M_DEV) {
        const struct devfile *want = devfile_find(sub);
        while (devfile_at((int)i) && devfile_at((int)i) != want) i++;
    } else {
        const struct cmd *want = shell_find_cmd(sub);
        while (shell_cmd_at((int)i) && shell_cmd_at((int)i) != want) i++;
    }
    return virtual_ino_at(m, i);
}

uint32_t vfs_device_number(uint64_t ino)
{
    uint64_t first = virtual_ino_at(M_DEV, 0);
    const struct devfile *f = ino >= first && ino - first < DEVFILE_MAX ? devfile_at((int)(ino - first)) : NULL;
    return f ? f->number : 0;
}

int vfs_stat(const char *path, struct vstat *st)
{
    uint64_t ino;
    return vfs_stat_ino(path, st, &ino);
}

int vfs_load(const char *path, size_t max, int owner, uint8_t **out, size_t *len)
{
    struct vstat st;
    if (vfs_stat(path, &st) || st.type != VT_FILE) return VE_NOENT;
    if (!st.size || st.size > max) return VE_INVAL;
    uint8_t *buf = kmalloc_owner((size_t)st.size, owner);
    if (!buf) return VE_NOMEM;
    int fd = vfs_open(path, VO_READ);
    size_t got = 0;
    for (int n; fd >= 0 && got < st.size && (n = vfs_read(fd, buf + got, (uint32_t)(st.size - got))) > 0; ) got += (size_t)n;
    if (fd >= 0) vfs_close(fd);
    if (got != st.size) { kfree(buf); return VE_IO; }
    *out = buf;
    *len = got;
    return 0;
}

int vfs_stat_ino(const char *path, struct vstat *st, uint64_t *ino)
{
    *ino = 0;
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    const char *sub;
    int r = vfs_resolve(path, abs);
    if (r) return r;
    int m = route(abs, &sub);
    memset(st, 0, sizeof(*st));
    if (m == M_SYS) {
        if (sys_is_dir(sub)) { st->type = VT_DIR; st->mode = 0555; *ino = virtual_ino(m, sub); return 0; }
        const struct pkg_shipped *p = sys_file(sub);
        if (!p) return VE_NOENT;
        st->type = VT_FILE; st->mode = 0444; st->size = (uint64_t)(p->end - p->start);
        *ino = virtual_ino(m, sub);
        return 0;
    }
    if (m != M_DISK) {
        if (!*sub) { st->type = VT_DIR; st->mode = 0555; *ino = virtual_ino(m, sub); return 0; }
        if (m == M_PROC) {
            /* "self" is a folder to stand in: programs chdir() to it. Its entries are made by the calls that take
             * their paths (proc/maps.c, proc/syscall.c) */
            if (!strcmp(sub, "self")) { st->type = VT_DIR; st->mode = 0555; *ino = virtual_ino_at(m, 0xffffff); return 0; }
            if (proc_find(sub) < 0) return VE_NOENT;
            st->type = VT_FILE; st->mode = 0444;
            *ino = virtual_ino(m, sub);
            return 0;
        }
        if (m == M_BIN) {
            const struct cmd *c = shell_find_cmd(sub);
            if (!c) return VE_NOENT;
            st->type = VT_FILE; st->mode = (c->flags & CMD_ROOT) ? 0700 : 0755;
            *ino = virtual_ino(m, sub);
            return 0;
        }
        if (!devfile_find(sub)) return VE_NOENT;
        st->type = VT_DEV; st->mode = 0666;
        *ino = virtual_ino(m, sub);
        return 0;
    }
    if (!mounted) return VE_IO;
    struct fsd_info info;
    lock();
    r = walk(abs);
    if (!r) r = fsd_stat(abs, &info);
    unlock();
    if (r) return r;
    stat_of(&info, st);
    *ino = info.ino;
    return 0;
}

int vfs_readlink(const char *path, char *buf, size_t cap)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    const char *sub;
    int r = vfs_resolve(path, abs);
    if (r) return r;
    if (route(abs, &sub) != M_DISK) return VE_INVAL;    /* there are no links there */
    if (!mounted) return VE_IO;
    lock();
    r = walk(abs);
    if (!r) r = fsd_readlink(abs, buf, cap);
    unlock();
    return r;
}

static bool sysapp_locked(const char *abs);

/* pipe: where a named pipe is reported, NULL: the caller cannot open one */
static int do_open(const char *path, int flags, uint16_t mode, struct vfs_fifo *pipe)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    const char *sub;
    int r = vfs_resolve(path, abs);
    if (r) return r;
    int m = route(abs, &sub);

    if ((flags & (VO_WRITE | VO_CREAT | VO_TRUNC)) && sysapp_locked(abs)) return VE_ACCES;
    if (m == M_PROC) {
        if (!*sub) return VE_ISDIR;
        int idx = proc_find(sub);
        if (idx < 0) return VE_NOENT;
        if (flags & VO_WRITE) return VE_ACCES;
        if (!proc_may_open(idx)) return VE_ACCES;
        int fd = fd_alloc(K_BUF);
        if (fd < 0) return fd;
        slot(fd)->mode = VO_READ;
        slot(fd)->vino = virtual_ino(m, sub);
        int size = proc_size(idx);
        slot(fd)->buf = kmalloc_owner((size_t)size, OWNER_KERNEL);
        if (!slot(fd)->buf) { slot(fd)->kind = K_FREE; return VE_NOMEM; }
        slot(fd)->len = (uint32_t)proc_generate(idx, slot(fd)->buf, size);
        return fd;
    }
    if (m == M_DEV) {
        if (!*sub) return VE_ISDIR;
        const struct devfile *df = devfile_find(sub);
        if (!df) return VE_NOENT;
        int fd = fd_alloc(K_DEV);
        if (fd < 0) return fd;
        slot(fd)->mode = open_mode(flags);
        slot(fd)->df = df;
        slot(fd)->obj = df->ctx;
        slot(fd)->vino = virtual_ino(m, sub);
        if (df->ops->open) {
            int e = df->ops->open(df->ctx, (const struct proc *)current_task->proc, slot(fd)->mode, &slot(fd)->obj);
            if (e) { slot(fd)->kind = K_FREE; return e; }
        }
        return fd;
    }

    if (m == M_BIN) return !*sub ? VE_ISDIR : shell_find_cmd(sub) ? VE_ACCES : VE_NOENT;
    if (m == M_SYS) {
        if (sys_is_dir(sub)) return VE_ISDIR;
        const struct pkg_shipped *p = sys_file(sub);
        if (!p) return VE_NOENT;
        if (flags & VO_WRITE) return VE_ROFS;
        int fd = fd_alloc(K_BUF);
        if (fd < 0) return fd;
        slot(fd)->mode = VO_READ;
        slot(fd)->vino = virtual_ino(m, sub);
        slot(fd)->len = (uint32_t)(p->end - p->start);
        slot(fd)->buf = kmalloc_owner(slot(fd)->len, OWNER_KERNEL);     /* a copy, as for /proc: these files are small */
        if (!slot(fd)->buf) { slot(fd)->kind = K_FREE; return VE_NOMEM; }
        memcpy(slot(fd)->buf, p->start, slot(fd)->len);
        return fd;
    }

    if (!mounted) return VE_IO;
    int fd = fd_alloc(K_FILE);
    if (fd < 0) return fd;
    slot(fd)->mode = open_mode(flags);
    slot(fd)->append = flags & VO_APPEND;
    slot(fd)->passwd = (flags & (VO_WRITE | VO_TRUNC | VO_APPEND)) && !strcmp(abs, "/etc/passwd");
    slot(fd)->code_place = vfs_code_path(abs);
    struct fsd_info info;
    bool exists = false;
    lock();
    if (slot(fd)->passwd) passwd_generation++;            /* the open may truncate; counted under the lock */
    r = walk(abs);
    if (!r) {
        int e = fsd_stat(abs, &info);
        exists = e == 0;
        if (e && e != VE_NOENT) r = e;
    }
    if (!r && exists) {
        if ((flags & VO_CREAT) && (flags & VO_EXCL)) r = VE_EXIST;
        else if (info.dir) r = VE_ISDIR;
        else if (info.link) r = VE_LOOP;    /* whatever mode it carries: the caller has to learn that it is one */
        else {
            /* truncating and appending change the file, whatever the descriptor may do afterwards */
            int want = ((open_mode(flags) & VO_READ) ? 4 : 0) | ((flags & (VO_WRITE | VO_TRUNC | VO_APPEND)) ? 2 : 0);
            if (!may(&info, want)) r = VE_ACCES;
            else if ((want & 2) && pagecache_executing(info.ino)) r = VE_TXTBSY;
            else if (info.fifo && !pipe) r = VE_NOTSUP;
        }
    } else if (!r) {
        if (!(flags & VO_CREAT)) r = VE_NOENT;
        else { r = parent_meta(abs, &info); if (!r && !may(&info, 3)) r = VE_ACCES; }
    }
    if (!r && exists && info.fifo) {        /* nothing for the driver to open (O_TRUNC does nothing to a pipe) */
        r = fifo_hold(abs, &info);
        if (!r) *pipe = (struct vfs_fifo){ FIFO_DEV, info.ino };
        unlock();
        slot(fd)->kind = K_FREE;
        return r ? r : VFS_IS_FIFO;
    }
    /* the driver gets the same access mode as the descriptor: a driver may check it too */
    struct fsd_new as = { current_task->uid, current_task->gid, (uint16_t)(mode & 01777) };
    if (!r) r = fsd_open(&slot(fd)->h, abs, (flags & ~(VO_READ | VO_WRITE)) | open_mode(flags), &as);
    if (!r && (flags & VO_TRUNC)) pagecache_resized(slot(fd)->h, 0);
    else if (r && (flags & VO_TRUNC) && exists && info.ino) pagecache_stale(info.ino);
    if (!r) slot(fd)->wb_seen = pagecache_error_mark_of(fsd_file_id(slot(fd)->h));
    if (!r) name_entry(slot(fd), abs);
    if (!r && !exists) fsn_event(abs, FSN_CREATE, 0, false);
    else if (!r && (flags & VO_TRUNC) && (flags & VO_WRITE)) fsn_event(abs, FSN_MODIFY, 0, false);
    unlock();
    if (r) { slot(fd)->kind = K_FREE; return r; }
    return fd;
}

int vfs_create(const char *path, int flags, uint16_t mode)
{
    task_nokill_enter();
    int r = do_open(path, flags, mode, NULL);
    task_nokill_leave();
    return r;
}

int vfs_create_or_fifo(const char *path, int flags, uint16_t mode, struct vfs_fifo *fifo)
{
    task_nokill_enter();
    int r = do_open(path, flags, mode, fifo);
    task_nokill_leave();
    if (r == VFS_IS_FIFO) vfs_names_release();      /* the caller is about to wait for the other end */
    return r;
}

int vfs_open(const char *path, int flags) { return vfs_create(path, flags, 0644); }

int vfs_read(int fd, void *buf, uint32_t n)
{
    struct vfile *v = fd_get(fd);
    if (!v) return VE_BADF;
    if ((v->kind == K_FILE || v->kind == K_BUF || v->kind == K_DEV) && !(v->mode & VO_READ)) return VE_BADF;
    switch (v->kind) {
    case K_FILE: {
        if (!mounted) return VE_IO;
        lock();
        int r = (int)pagecache_serve(v->h, v->path ? v->path : "", buf, n);
        if ((uint32_t)r < n) {                  /* the rest, or all of it, from the driver */
            uint8_t *rest = (uint8_t *)buf + r;
            int got = fsd_read(v->h, rest, n - (uint32_t)r);
            pagecache_read(v->h, rest, got);
            if (got >= 0) r += got;
            else if (!r) r = got;
        }
        unlock();
        return r;
    }
    case K_BUF: {
        uint32_t left = v->len - v->pos;
        if (n > left) n = left;
        memcpy(buf, v->buf + v->pos, n);
        v->pos += n;
        return (int)n;
    }
    case K_DEV:
        return v->df->ops->read ? (int)v->df->ops->read(v->obj, buf, n) : VE_INVAL;
    default:
        return VE_ISDIR;
    }
}

int vfs_write(int fd, const void *buf, uint32_t n)
{
    struct vfile *v = fd_get(fd);
    if (!v) return VE_BADF;
    if ((v->kind == K_FILE || v->kind == K_BUF || v->kind == K_DEV) && !(v->mode & VO_WRITE)) return VE_BADF;
    if (v->kind == K_DEV) return v->df->ops->write ? (int)v->df->ops->write(v->obj, buf, n) : VE_INVAL;
    if (v->kind != K_FILE) return VE_ACCES;
    if (!mounted) return VE_IO;
    igd_guard_wait_writes();                /* before the lock: reads go on while writes are held */
    lock();
    if (v->passwd) passwd_generation++;
    /* the account database is never kept back: it has to be on the disk with the next commit of any kind */
    int r = v->passwd ? -1 : pagecache_wb_write(v->h, v->path ? v->path : "", buf, n, v->append);
    bool through = r < 0;
    if (through) r = fsd_write(v->h, buf, n);
    if (r > 0 && fsn_watches && v->path && !v->gone) fsn_event(v->path, FSN_MODIFY, 0, false);
    if (through) pagecache_wrote(v->h, buf, n, r);
    unlock();
    return r;
}

/* ---- calls behind lseek, fstat and ftruncate (fsync: vfs_fsync, sync: vfs_sync) ---- */
int64_t vfs_seek(int fd, int64_t off, int whence)       /* whence: VS_SET, VS_CUR, VS_END; returns the new position */
{
    struct vfile *v = fd_get(fd);
    if (!v) return VE_BADF;
    if (v->kind == K_FILE) {
        uint64_t pos = 0;
        if (!mounted) return VE_IO;
        lock();
        int r = fsd_seek(v->h, off, whence, &pos);
        unlock();
        return r ? r : (int64_t)pos;
    }
    if (v->kind == K_BUF) {
        int64_t pos = whence == VS_SET ? off : whence == VS_CUR ? (int64_t)v->pos + off : (int64_t)v->len + off;
        if (pos < 0 || pos > (int64_t)v->len) return VE_INVAL;
        v->pos = (uint32_t)pos;
        return pos;
    }
    return v->kind == K_DEV ? 0 : VE_INVAL;
}

/* What the driver knows of an open entry. Where it keeps no owner and mode by handle (littlefs), they are read
 * by the path, which follows renames; a removed file has none then. File system lock held. */
static int open_meta(struct vfile *v, struct fsd_info *m)
{
    int r = fsd_fstat(v->h, m);
    if (r || fsd_handle_meta() || !v->path || v->gone) return r;
    struct fsd_info at;
    r = fsd_stat(v->path, &at);
    if (!r) { m->uid = at.uid; m->gid = at.gid; m->mode = at.mode; }
    return r;
}

/* Gives an open file this owner and mode. File system lock held. */
static int set_open_meta(struct vfile *v, uint16_t uid, uint16_t gid, uint16_t mode)
{
    if (!fsd_handle_meta()) return v->path && !v->gone ? fsd_setmeta(v->path, uid, gid, mode) : VE_NOENT;
    int r = fsd_fchmod(v->h, mode);
    return r ? r : fsd_fchown(v->h, uid, gid);
}

int vfs_fstat(int fd, struct vstat *st)
{
    uint64_t ino;
    return vfs_fstat_ino(fd, st, &ino);
}

int vfs_fstat_ino(int fd, struct vstat *st, uint64_t *ino)
{
    *ino = 0;
    struct vfile *v = fd_get(fd);
    if (!v) return VE_BADF;
    memset(st, 0, sizeof(*st));
    switch (v->kind) {
    case K_FILE: {
        struct fsd_info info;
        if (!mounted) return VE_IO;
        lock();
        int r = open_meta(v, &info);
        unlock();
        if (r) return r;
        st->type = VT_FILE; st->size = info.size; st->uid = info.uid; st->gid = info.gid; st->mode = info.mode;
        st->atime = info.atime; st->mtime = info.mtime; st->ctime = info.ctime;
        st->nlink = info.nlink;
        *ino = info.ino;
        return 0;
    }
    case K_BUF:  st->type = VT_FILE; st->size = v->len; st->mode = 0444; *ino = v->vino; return 0;
    case K_DEV:  st->type = VT_DEV; st->mode = 0666; *ino = v->vino; return 0;
    case K_DIR: {
        /* A folder of the disk says who owns it, as stat() of its path does: programs check that through the
         * descriptor before they use a folder they made. A driver's folder handle holds no attributes. */
        struct fsd_info info;
        int r = VE_NOENT;
        if (!mounted) return VE_IO;
        lock();
        if (v->path && !v->gone) r = fsd_stat(v->path, &info);
        unlock();
        st->type = VT_DIR; st->mode = 0755;
        if (r) return 0;                    /* removed since: nothing left to ask */
        st->uid = info.uid; st->gid = info.gid; st->mode = info.mode;
        st->atime = info.atime; st->mtime = info.mtime; st->ctime = info.ctime;
        st->nlink = info.nlink;
        *ino = info.ino;
        return 0;
    }
    default:     st->type = VT_DIR; st->mode = 0755; *ino = v->vino; return 0;
    }
}

#define COPY_MOST    (4u << 20)         /* bytes copied, or */
#define CLONE_MOST   (256u << 20)       /* shared, under one hold of the lock */
#define SLOW_MOST    (256u << 10)       /* copied, where one of the files is on a further volume */
#define COPY_CHUNK   (64u << 10)

/* The bytes of src that can be shared with dst at these places: all of len, a whole number of blocks of it, or 0 */
static uint64_t sharable(uint64_t off_in, uint64_t off_out, uint64_t len, uint64_t src_size, uint64_t dst_size)
{
    if ((off_in | off_out) & 4095) return 0;
    if (off_in + len == src_size && off_out + len >= dst_size) return len;     /* also the last, partial block */
    return len & ~(uint64_t)4095;
}

static int64_t copy_locked(struct vfile *in, uint64_t off_in, struct vfile *out, uint64_t off_out, uint64_t len,
                           bool clone, uint8_t *buf)
{
    struct fsd_info src, dst;
    int r = fsd_fstat(in->h, &src);
    if (!r) r = fsd_fstat(out->h, &dst);
    if (r) return r;
    if (clone) len = src.size;
    else if (off_in >= src.size) return 0;
    else if (len > src.size - off_in) len = src.size - off_in;
    if (len > CLONE_MOST && !clone) len = CLONE_MOST;
    if (off_out > INT64_MAX - len) return VE_INVAL;
    if (src.ino && src.ino == dst.ino && off_in < off_out + len && off_out < off_in + len && len) return VE_INVAL;
    if (!len) return 0;

    uint64_t n = sharable(off_in, off_out, len, src.size, dst.size);
    if (clone && n != len) return VE_INVAL;
    if (n) {
        if (n > CLONE_MOST && !clone) n = CLONE_MOST & ~(uint64_t)4095;
        r = fsd_clone(out->h, off_out, in->h, off_in, n);
        if (!r) return (int64_t)n;
        /* refused for a reason that a plain copy does not share: a tail that may not be cloned, or no sharing */
        if (clone || (r != VE_INVAL && r != VE_NOTSUP)) return r;
    }

    /* less with a further volume, whose drive may be slow; the numbers of its files say so (fsdrv.h) */
    uint32_t most = (src.ino | dst.ino) >> 48 ? SLOW_MOST : COPY_MOST;
    if (len > most) len = most;
    uint64_t done = 0;
    while (done < len) {
        uint32_t c = len - done < COPY_CHUNK ? (uint32_t)(len - done) : COPY_CHUNK;
        int got = fsd_pread(in->h, off_in + done, buf, c);
        if (got == VE_NODEV) return VE_NOTSUP;                  /* littlefs reads by position only */
        if (got <= 0) return done ? (int64_t)done : got;
        r = fsd_pwrite(out->h, off_out + done, buf, (uint32_t)got);
        if (r) return done ? (int64_t)done : r;
        done += (uint32_t)got;
    }
    return (int64_t)done;
}

int64_t vfs_copy(int in, uint64_t off_in, int out, uint64_t off_out, uint64_t len, bool clone)
{
    struct vfile *a = fd_get(in), *b = fd_get(out);
    if (!a || !b) return VE_BADF;
    if (a->kind != K_FILE || b->kind != K_FILE) return VE_INVAL;
    if (!(a->mode & VO_READ) || !(b->mode & VO_WRITE)) return VE_BADF;
    if (!mounted) return VE_IO;
    uint8_t *buf = kmalloc_owner(COPY_CHUNK, OWNER_KERNEL);
    if (!buf) return VE_NOMEM;
    lock();
    if (b->passwd) passwd_generation++;
    /* the copy works on what the driver holds */
    int64_t done = pagecache_wb_file(fsd_file_id(a->h));
    if (!done) done = pagecache_wb_file(fsd_file_id(b->h));
    if (!done) done = copy_locked(a, off_in, b, off_out, len, clone, buf);
    /* also after a failure: a step of it may have reached the file */
    pagecache_changed(b->h, off_out, done > 0 ? (uint64_t)done : len);
    if (done > 0 && fsn_watches && b->path && !b->gone) fsn_event(b->path, FSN_MODIFY, 0, false);
    unlock();
    kfree(buf);
    return done;
}

int vfs_truncate(int fd, uint64_t size)
{
    struct vfile *v = fd_get(fd);
    if (!v) return VE_BADF;
    if (v->kind != K_FILE) return VE_INVAL;
    if (!(v->mode & VO_WRITE)) return VE_BADF;
    if (!mounted) return VE_IO;
    lock();
    if (v->passwd) passwd_generation++;
    if (pagecache_executing(fsd_file_id(v->h))) { unlock(); return VE_TXTBSY; }
    int r = fsd_truncate(v->h, size);
    if (!r && fsn_watches && v->path && !v->gone) fsn_event(v->path, FSN_MODIFY, 0, false);
    if (!r) pagecache_resized(v->h, size);
    else pagecache_stale(fsd_file_id(v->h));
    unlock();
    return r;
}

int vfs_allocate(int fd, uint64_t end)
{
    struct vfile *v = fd_get(fd);
    if (!v || !(v->mode & VO_WRITE)) return VE_BADF;
    if (v->kind != K_FILE) return VE_NODEV;
    if (!mounted) return VE_IO;
    lock();                                     /* from the size to the change: a file is never made shorter */
    struct fsd_info info;
    int r = pagecache_executing(fsd_file_id(v->h)) ? VE_TXTBSY : fsd_fstat(v->h, &info);
    bool grow = !r && end > info.size;
    if (grow) {
        if (v->passwd) passwd_generation++;
        r = fsd_truncate(v->h, end);
        if (!r) pagecache_resized(v->h, end);
        else pagecache_stale(fsd_file_id(v->h));
    }
    if (!r && fsn_watches && v->path && !v->gone) fsn_event(v->path, FSN_MODIFY, 0, false);
    unlock();
    return r;
}

static int do_close(int fd)
{
    struct vfile *v = fd_get(fd);
    int r = 0;
    if (!v) return VE_BADF;
    if ((v->kind == K_FILE || v->kind == K_DIR) && !mounted) {
        r = VE_IO;                              /* the file system went away (vfs_fs_failed): the handle is lost with it */
        kfree(v->path);
        v->path = NULL;
        lock_drop(LOCK_FILE, (uint64_t)fd + 1, 0);
    } else if (v->kind == K_FILE || v->kind == K_DIR) {
        lock();
        if (v->passwd) passwd_generation++;             /* before and after: the close may commit */
        uint64_t ino = v->kind == K_FILE ? fsd_file_id(v->h) : 0;
        r = v->kind == K_FILE ? fsd_close(v->h) : fsd_closedir(v->h);
        pagecache_wb_closed(ino);
        if (v->passwd) passwd_generation++;
        if (fsn_watches && v->kind == K_FILE && (v->mode & VO_WRITE) && v->path && !v->gone) fsn_event(v->path, FSN_CLOSE_WRITE, 0, false);
        kfree(v->path);
        v->path = NULL;
        unlock();
        lock_drop(LOCK_FILE, (uint64_t)fd + 1, 0);      /* its flock() */
    } else if (v->kind == K_BUF) {
        kfree(v->buf);
    } else if (v->kind == K_DEV && v->df->ops->close) {
        v->df->ops->close(v->obj);
    }
    v->kind = K_FREE;
    return r;
}

const struct fdops *vfs_devfile(int fd, void **obj)
{
    struct vfile *v = fd_get(fd);
    if (!v || v->kind != K_DEV) return NULL;
    *obj = v->obj;
    return v->df->ops;
}

/* One more holder of an open file (a descriptor passed to another process): it stays open, with its position,
 * until every holder has called vfs_close(). It no longer closes with the task that opened it. */
int vfs_share(int fd)
{
    irq_state_t f = arch_irq_save();
    struct vfile *v = fd_get(fd);
    int r = !v ? VE_BADF : v->shared == 255 ? VE_MFILE : 0;
    if (!r) { v->shared++; v->owner = -1; }
    arch_irq_restore(f);
    return r;
}

int vfs_hold(int fd)
{
    irq_state_t f = arch_irq_save();
    struct vfile *v = fd_get(fd);
    int r = !v ? VE_BADF : v->shared == 255 ? VE_MFILE : 0;
    if (!r) v->shared++;
    arch_irq_restore(f);
    return r;
}

int vfs_close(int fd)
{
    irq_state_t f = arch_irq_save();
    struct vfile *v = fd_get(fd);
    bool others = v && v->shared;
    if (others) v->shared--;
    arch_irq_restore(f);
    if (others) return 0;
    task_nokill_enter();
    int r = do_close(fd);
    task_nokill_leave();
    return r;
}

static int do_opendir(const char *path)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    const char *sub;
    int r = vfs_resolve(path, abs);
    if (r) return r;
    int m = route(abs, &sub);
    if (m == M_SYS) {
        if (!sys_is_dir(sub)) return sys_file(sub) ? VE_NOTDIR : VE_NOENT;
        int fd = fd_alloc(K_LIST);
        if (fd < 0) return fd;
        slot(fd)->mount = M_SYS;
        slot(fd)->vino = virtual_ino(m, sub);
        slot(fd)->obj = *sub ? (void *)pkg_shipped : NULL;      /* which of the two folders */
        return fd;
    }
    if (m != M_DISK) {
        if (*sub) {
            bool found = m == M_PROC ? proc_find(sub) >= 0 : m == M_BIN ? shell_find_cmd(sub) != NULL : devfile_find(sub) != NULL;
            return found ? VE_NOTDIR : VE_NOENT;
        }
        int fd = fd_alloc(K_LIST);
        if (fd < 0) return fd;
        slot(fd)->mount = (uint8_t)m;
        slot(fd)->vino = virtual_ino(m, sub);
        return fd;
    }
    if (!mounted) return VE_IO;
    int fd = fd_alloc(K_DIR);
    if (fd < 0) return fd;
    struct fsd_info info;
    lock();
    r = walk(abs);
    if (!r) r = fsd_stat(abs, &info);
    if (!r && !info.dir) r = VE_NOTDIR;
    if (!r && !may(&info, 4)) r = VE_ACCES;
    if (!r) r = fsd_opendir(&slot(fd)->h, abs);
    if (!r) name_entry(slot(fd), abs);
    unlock();
    if (r) { slot(fd)->kind = K_FREE; return r; }
    return fd;
}

int vfs_opendir(const char *path)
{
    task_nokill_enter();
    int r = do_opendir(path);
    task_nokill_leave();
    return r;
}

int vfs_readdir(int fd, struct vdirent *de)
{
    uint64_t ino;
    return vfs_readdir_ino(fd, de, &ino);
}

int vfs_readdir_ino(int fd, struct vdirent *de, uint64_t *ino)
{
    *ino = 0;
    struct vfile *v = fd_get(fd);
    if (!v) return VE_BADF;
    de->size = 0; de->uid = 0; de->gid = 0;
    if (v->kind == K_LIST) {
        if (v->mount == M_SYS && v->obj) {
            const struct pkg_shipped *p = (const struct pkg_shipped *)v->obj + v->pos;
            if (!p->file) return 0;
            strlcpy(de->name, p->file, VNAME_MAX);
            de->type = VT_FILE; de->mode = 0444; de->size = (uint64_t)(p->end - p->start);
        } else if (v->mount == M_SYS) {
            if (v->pos) return 0;
            strlcpy(de->name, SYS_PACKAGES, VNAME_MAX);
            de->type = VT_DIR; de->mode = 0555;
        } else if (v->mount == M_BIN) {
            const struct cmd *c = shell_cmd_at((int)v->pos);
            if (!c) return 0;
            strlcpy(de->name, c->name, VNAME_MAX);
            de->type = VT_FILE; de->mode = (c->flags & CMD_ROOT) ? 0700 : 0755;
        } else {
            const struct devfile *df = v->mount == M_DEV ? devfile_at((int)v->pos) : NULL;
            if (v->mount == M_PROC ? (int)v->pos >= proc_count() : !df) return 0;
            strlcpy(de->name, df ? df->name : proc_name((int)v->pos), VNAME_MAX);
            de->type = v->mount == M_PROC ? VT_FILE : VT_DEV;
            de->mode = v->mount == M_PROC ? 0444 : 0666;
        }
        *ino = virtual_ino_at(v->mount, v->pos);
        v->pos++;
        return 1;
    }
    if (v->kind != K_DIR) return VE_NOTDIR;
    if (!mounted) return VE_IO;
    struct fsd_info info;
    lock();
    int r = fsd_readdir(v->h, de->name, &info);
    unlock();
    if (r <= 0) return r;
    de->type = type_of(&info);
    de->size = info.size;
    de->uid = info.uid; de->gid = info.gid; de->mode = info.mode;
    *ino = info.ino;
    return 1;
}

/* Resolve a path that must live on the disk's file system */
/* The updated copies of system apps are written by their installer alone: no process, no command of the console
 * or of an SSH session (include/sysapp.h) */
static bool sysapp_locked(const char *abs) { return sysapp_protected(abs) && !sysapp_writing(); }

static int disk_path(const char *path, char *abs)
{
    const char *sub;
    int r = vfs_resolve(path, abs);
    if (r) return r;
    if (route(abs, &sub) != M_DISK) return VE_ROFS;
    if (!mounted) return VE_IO;
    return sysapp_locked(abs) ? VE_ACCES : 0;
}

static bool is_mount_point(const char *abs)
{
    return !strcmp(abs, "/") || !strcmp(abs, "/proc") || !strcmp(abs, "/dev") || !strcmp(abs, "/bin") ||
           !strcmp(abs, "/system");
}

/* May the current task add or remove the entry 'abs' in its parent directory? (call locked) */
static int may_change_entry(char *abs, bool removing)
{
    struct fsd_info pm, m;
    int r = walk(abs);
    if (!r) r = parent_meta(abs, &pm);
    if (r) return r;
    if (!may(&pm, 3)) return VE_ACCES;
    /* sticky directory (like /tmp): only the owner of the entry or of the directory */
    if (removing && (pm.mode & 01000) && current_task->uid && !fsd_stat(abs, &m)
        && current_task->uid != m.uid && current_task->uid != pm.uid) return VE_ACCES;
    return 0;
}

/* The parts of mkdir and rename that run under the lock, on absolute paths */
static int mkdir_locked(char *abs, uint16_t mode)
{
    int r = may_change_entry(abs, false);
    if (!r) r = fsd_mkdir(abs, &(struct fsd_new){ current_task->uid, current_task->gid, (uint16_t)(mode & 01777) });
    return r;
}

static int rename_locked(char *a, char *b, int flags)
{
    struct fsd_info info;
    int r = may_change_entry(a, true);
    if (!r) r = may_change_entry(b, true);
    if (!r && (flags & VR_NOREPLACE) && fsd_stat(b, &info) == 0) r = VE_EXIST;
    if (!r) {
        uint64_t moved = ino_of(a), replaced = ino_of(b);
        bool dir = is_folder(a);
        entry_goes(a, b);
        r = fsd_rename(a, b);
        if (!r) {
            entries_moved(a, b, dir);
            pagecache_unnamed(replaced);
            if (replaced != moved) fifo_unnamed(replaced);      /* else two names of one file: nothing happened */
            fifo_refresh(b);
        }
    }
    return r;
}

int vfs_mkdir_mode(const char *path, uint16_t mode)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    int r = disk_path(path, abs);
    if (r) return r;
    lock();
    r = mkdir_locked(abs, mode);
    if (!r) fsn_event(abs, FSN_CREATE, 0, true);
    unlock();
    return r;
}

int vfs_mkdir_as(const char *path, uint16_t uid, uint16_t gid, uint16_t mode)
{
    PATH_BUF(abs);
    if (current_task->uid) return VE_ACCES;
    if (!abs) return VE_NOMEM;
    int r = disk_path(path, abs);
    if (r) return r;
    lock();
    r = may_change_entry(abs, false);
    if (!r) r = fsd_mkdir(abs, &(struct fsd_new){ uid, gid, (uint16_t)(mode & 01777) });
    if (!r) fsn_event(abs, FSN_CREATE, 0, true);
    unlock();
    return r;
}

int vfs_mkdir(const char *path) { return vfs_mkdir_mode(path, 0755); }

static int mknode(const char *path, uint16_t mode, bool sock)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    int r = disk_path(path, abs);
    if (r) return r;
    lock();
    r = may_change_entry(abs, false);
    struct fsd_new as = { current_task->uid, current_task->gid, (uint16_t)(mode & 01777) };
    if (!r) r = sock ? fsd_mksock(abs, &as) : fsd_mkfifo(abs, &as);
    if (!r) fsn_event(abs, FSN_CREATE, 0, false);
    unlock();
    return r;
}

int vfs_mkfifo(const char *path, uint16_t mode) { return mknode(path, mode, false); }
int vfs_mksock(const char *path, uint16_t mode) { return mknode(path, mode, true); }

int vfs_symlink(const char *target, const char *path)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    int r = disk_path(path, abs);
    if (!r && sysapp_parent(abs)) r = VE_ACCES;
    if (r) return r;
    lock();
    r = may_change_entry(abs, false);
    if (!r) r = fsd_symlink(abs, target, &(struct fsd_new){ current_task->uid, current_task->gid, 0777 });
    if (!r) fsn_event(abs, FSN_CREATE, 0, false);
    unlock();
    return r;
}

/* type: VT_DIR removes an empty folder only, VT_FILE anything but a folder, 0 either */
int vfs_remove_type(const char *path, int type)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    int r = disk_path(path, abs);
    if (!r && sysapp_parent(abs)) r = VE_ACCES;
    if (r) return r;
    if (is_mount_point(abs)) return VE_ACCES;
    names_lock();
    lock();
    r = may_change_entry(abs, true);
    if (!r && type) {
        struct fsd_info info;
        r = fsd_stat(abs, &info);
        if (!r && info.dir != (type == VT_DIR)) r = info.dir ? VE_ISDIR : VE_NOTDIR;
    }
    if (!r) {
        uint64_t gone = ino_of(abs);
        bool dir = is_folder(abs);
        entry_goes(abs, NULL);
        r = fsd_remove(abs);
        if (!r) { entries_moved(abs, NULL, dir); pagecache_unnamed(gone); fifo_unnamed(gone); }
    }
    unlock();
    names_unlock();
    return r;
}

int vfs_remove(const char *path) { return vfs_remove_type(path, 0); }

int vfs_rename2(const char *from, const char *to, int flags)
{
    if (flags & ~VR_NOREPLACE) return VE_INVAL;
    PATH_BUF(a);
    PATH_BUF(b);
    if (!a || !b) return VE_NOMEM;
    int r = disk_path(from, a);
    if (!r) r = disk_path(to, b);
    if (!r && (sysapp_parent(a) || sysapp_parent(b))) r = VE_ACCES;
    if (r) return r;
    if (is_mount_point(a) || is_mount_point(b)) return VE_ACCES;
    names_lock();
    lock();
    r = rename_locked(a, b, flags);
    unlock();
    names_unlock();
    return r;
}

int vfs_rename(const char *from, const char *to) { return vfs_rename2(from, to, 0); }

/* A hard link (docs/system/links-design.md, section 6): a regular file only, by its owner or root, as a new name */
static int link_locked(char *a, char *b)
{
    struct fsd_info m, there;
    int r = walk(a);
    if (!r) r = fsd_stat(a, &m);
    if (r) return r;
    if (m.dir || m.link) return VE_PERM;            /* no folder; the link itself is not linked (Linux follows it) */
    if (current_task->uid && current_task->uid != m.uid) return VE_PERM;
    r = may_change_entry(b, false);
    if (!r && fsd_stat(b, &there) == 0) r = VE_EXIST;
    if (!r) r = fsd_link(a, b);
    if (!r) { fifo_refresh(b); fsn_event(b, FSN_CREATE, 0, false); }
    return r;
}

int vfs_link(const char *from, const char *to)
{
    PATH_BUF(a);
    PATH_BUF(b);
    if (!a || !b) return VE_NOMEM;
    int r = disk_path(from, a);
    if (!r) r = disk_path(to, b);
    if (!r && (sysapp_parent(a) || sysapp_parent(b))) r = VE_ACCES;
    if (r) return r;
    if (is_mount_point(b)) return VE_EXIST;
    rmutex_lock(&names);
    lock();
    r = link_locked(a, b);
    unlock();
    rmutex_unlock(&names);
    return r;
}

/* Root gives a file to anybody. Its owner may only leave the user as it is and set the group to their own (there
 * are no supplementary groups) or to the one the file has. -1: not changed. */
static bool may_chown(const struct fsd_info *m, int uid, int gid)
{
    const struct task *t = current_task;
    if (!t->uid) return true;
    return t->uid == m->uid && (uid < 0 || uid == m->uid) && (gid < 0 || gid == t->gid || gid == m->gid);
}

/* Change mode and/or owner. Pass -1 to keep a field. */
static int change_meta(const char *path, int mode, int uid, int gid)
{
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    struct fsd_info m;
    int r = disk_path(path, abs);
    if (r) return r;
    if (!abs[1]) return VE_ACCES;
    lock();
    r = walk(abs);
    if (!r) r = fsd_stat(abs, &m);
    if (!r) {
        if (!may_chown(&m, uid, gid)) r = VE_ACCES;     /* both -1, as for a mode: the owner or root */
        else if (mode >= 0 && m.link) r = VE_LOOP;     /* a link's mode is fixed; its owner may change */
        else r = fsd_setmeta(abs, uid >= 0 ? (uint16_t)uid : m.uid, gid >= 0 ? (uint16_t)gid : m.gid,
                          mode >= 0 ? (uint16_t)(mode & 01777) : m.mode);
        if (!r) pagecache_wb_touch(m.ino);
        if (!r) { fifo_refresh(abs); fsn_event(abs, FSN_ATTRIB, 0, m.dir); }
    }
    unlock();
    return r;
}

int vfs_chmod(const char *path, uint16_t mode)              { return change_meta(path, mode, -1, -1); }

int vfs_fchmod(int fd, uint16_t mode)
{
    struct vfile *v = fd_get(fd);
    struct fsd_info m;
    if (!v) return VE_BADF;
    /* The path was checked for whoever opened it. One that was given away or received (owner -1 once shared) would
     * let its holder change a file it may not name. */
    int16_t me = (int16_t)((current_task->flags & TF_THREAD) ? current_task->app : current_task->id);
    if (v->kind != K_FILE || !(v->mode & VO_WRITE) || v->owner != me) return VE_ACCES;
    if (!mounted) return VE_IO;
    lock();
    int r = open_meta(v, &m);
    if (!r) r = current_task->uid == 0 || current_task->uid == m.uid ? set_open_meta(v, m.uid, m.gid, mode & 01777) : VE_ACCES;
    if (!r) pagecache_wb_touch(m.ino);
    if (!r && fsn_watches && v->path && !v->gone) fsn_event(v->path, FSN_ATTRIB, 0, false);
    unlock();
    return r;
}
int vfs_chown(const char *path, uint16_t uid, uint16_t gid) { return change_meta(path, -1, uid, gid); }
int vfs_set_owner(const char *path, int uid, int gid)        { return change_meta(path, -1, uid, gid); }
int vfs_fchown(int fd, uint16_t uid, uint16_t gid)           { return vfs_fset_owner(fd, uid, gid); }

int vfs_fset_owner(int fd, int uid, int gid)
{
    struct vfile *v = fd_get(fd);
    struct fsd_info m;
    if (!v) return VE_BADF;
    /* as vfs_fchmod(): only the one who opened it for writing */
    int16_t me = (int16_t)((current_task->flags & TF_THREAD) ? current_task->app : current_task->id);
    if (v->kind != K_FILE || !(v->mode & VO_WRITE) || v->owner != me) return VE_ACCES;
    if (!mounted) return VE_IO;
    lock();
    int r = open_meta(v, &m);
    if (!r) r = may_chown(&m, uid, gid) ? set_open_meta(v, uid >= 0 ? (uint16_t)uid : m.uid, gid >= 0 ? (uint16_t)gid : m.gid, m.mode) : VE_ACCES;
    if (!r) pagecache_wb_touch(m.ino);
    if (!r && fsn_watches && v->path && !v->gone) fsn_event(v->path, FSN_ATTRIB, 0, false);
    unlock();
    return r;
}

/* ---- times (vfs_utimens) ---- */
static bool times_valid(struct vfs_time t) { return t.nsec < 1000000000u || t.nsec == VTIME_NOW || t.nsec == VTIME_OMIT; }

/* t as the driver takes it: NULL to leave the time, else ns, filled in */
static const int64_t *time_ns(struct vfs_time t, int64_t now, int64_t *ns)
{
    const int64_t most = INT64_MAX / 1000000000 - 1;
    if (t.nsec == VTIME_OMIT) return NULL;
    int64_t sec = t.sec > most ? most : t.sec < -most ? -most : t.sec;
    *ns = t.nsec == VTIME_NOW ? now : sec * 1000000000 + t.nsec;
    return ns;
}

/* May the current task set the times of this file? to_now: both become the time of the call. */
static int may_set_times(const struct fsd_info *m, bool to_now, bool may_write)
{
    if (!current_task->uid || current_task->uid == m->uid || (to_now && may_write)) return 0;
    return to_now ? VE_ACCES : VE_PERM;
}

int vfs_utimens(const char *path, struct vfs_time atime, struct vfs_time mtime)
{
    if (!times_valid(atime) || !times_valid(mtime)) return VE_INVAL;
    if (atime.nsec == VTIME_OMIT && mtime.nsec == VTIME_OMIT) return 0;
    PATH_BUF(abs);
    if (!abs) return VE_NOMEM;
    struct fsd_info m;
    int r = disk_path(path, abs);
    if (r) return r;
    lock();
    r = walk(abs);
    if (!r) r = fsd_stat(abs, &m);
    if (!r) r = may_set_times(&m, atime.nsec == VTIME_NOW && mtime.nsec == VTIME_NOW, may(&m, 2));
    if (!r) {
        int64_t now = (int64_t)time_now_us() * 1000, a, c;
        r = pagecache_wb_file(m.ino);           /* held-back data is placed with its own, older times: first that */
        if (!r) r = fsd_set_times(abs, time_ns(atime, now, &a), time_ns(mtime, now, &c));
        if (!r) fifo_refresh(abs);
        if (!r && abs[1]) fsn_event(abs, FSN_ATTRIB, 0, m.dir);
    }
    unlock();
    return r;
}

int vfs_fifo_change(uint32_t dev, uint64_t ino, const struct vfs_attr *a)
{
    if (!times_valid(a->atime) || !times_valid(a->mtime)) return VE_INVAL;
    lock();
    struct fifo_use *u = *fifo_find(ino);
    int r = dev == FIFO_DEV && u && !u->st.nlink ? 0 : VE_NOENT;
    if (!r) {
        const struct fsd_info m = { .uid = u->st.uid, .gid = u->st.gid, .mode = u->st.mode };
        int64_t now = (int64_t)time_now_us() * 1000, ns;
        if (a->atime.nsec == VTIME_OMIT && a->mtime.nsec == VTIME_OMIT) r = may_chown(&m, a->uid, a->gid) ? 0 : VE_ACCES;
        else r = may_set_times(&m, a->atime.nsec == VTIME_NOW && a->mtime.nsec == VTIME_NOW, may(&m, 2));
        if (!r) {
            if (a->mode >= 0) u->st.mode = (uint16_t)(a->mode & 01777);
            if (a->uid >= 0) u->st.uid = (uint16_t)a->uid;
            if (a->gid >= 0) u->st.gid = (uint16_t)a->gid;
            if (time_ns(a->atime, now, &ns)) u->st.atime = ns / 1000000000;
            if (time_ns(a->mtime, now, &ns)) u->st.mtime = ns / 1000000000;
            u->st.ctime = now / 1000000000;
        }
    }
    unlock();
    return r;
}

int vfs_futimens(int fd, struct vfs_time atime, struct vfs_time mtime)
{
    if (!times_valid(atime) || !times_valid(mtime)) return VE_INVAL;
    struct vfile *v = fd_get(fd);
    struct fsd_info m;
    if (!v) return VE_BADF;
    if (atime.nsec == VTIME_OMIT && mtime.nsec == VTIME_OMIT) return 0;
    bool to_now = atime.nsec == VTIME_NOW && mtime.nsec == VTIME_NOW;
    int16_t me = (int16_t)((current_task->flags & TF_THREAD) ? current_task->app : current_task->id);
    /* "now" is what writing does, which whoever holds the descriptor may do. Another time needs the opener, for
     * whom the path was checked (vfs_fchmod) */
    if (v->kind != K_FILE || !(v->mode & VO_WRITE) || (!to_now && v->owner != me)) return VE_ACCES;
    if (!mounted) return VE_IO;
    lock();
    int r = open_meta(v, &m);
    if (!r) r = may_set_times(&m, to_now, true);
    if (!r) {
        int64_t now = (int64_t)time_now_us() * 1000, a, c;
        r = pagecache_wb_file(fsd_file_id(v->h));
        if (!r) r = fsd_fset_times(v->h, time_ns(atime, now, &a), time_ns(mtime, now, &c));
    }
    if (!r && fsn_watches && v->path && !v->gone) fsn_event(v->path, FSN_ATTRIB, 0, false);
    unlock();
    return r;
}

int vfs_fsync(int fd)
{
    struct vfile *v = fd_get(fd);
    if (!v) return VE_BADF;
    if (v->kind != K_FILE && v->kind != K_DIR) return 0;     /* nothing of the disk behind it */
    if (!mounted) return VE_IO;
    igd_guard_wait_writes();
    lock();
    int r = v->kind == K_DIR ? 0 : pagecache_wb_file(fsd_file_id(v->h));
    if (!r) r = v->kind == K_DIR ? fsd_fsyncdir(v->h) : fsd_fsync(v->h);
    if (v->passwd) passwd_generation++;         /* it commits too */
    unlock();
    return r;
}

int vfs_sync(void)
{
    if (!mounted) return 0;
    igd_guard_wait_writes();
    lock();
    int r = fsd_sync();
    unlock();
    return r;
}

/* Before the machine is switched off or restarted on purpose. Open files are not closed first: what they
 * have written is on the disk, and nothing runs afterwards. Once it holds the lock, it commits and unmounts the
 * system root before it writes a further volume. That order starts only here: whoever waits for the lock first,
 * here or earlier in the shutdown, still waits for a drive that hangs (docs/system/disks-design.md, 4.3). */
void vfs_shutdown(void)
{
    if (!mounted) return;
    lock();
    /* what open files still hold in memory (littlefs keeps it until the file is synced or closed); those of
     * further volumes are committed with their volume by fsd_unmount() */
    for (int i = 0; i < slots; i++) {
        const struct vfile *v = slot(i);
        if (v->kind != K_FILE || (v->path && strcmp(fsd_mount_point(v->path), "/"))) continue;
        if (fsd_fsync(v->h)) kprintf("[fs] an open file could not be written out\n");
    }
    mounted = false;
    /* each volume takes what the cache holds back for it with its last commit, the system root first; only then
     * does the cache forget the handles, which the driver has freed */
    int r = fsd_unmount();
    if (r) kprintf("[fs] unmount failed (%d)\n", r);
    pagecache_unmounted();
    /* not unlocked on purpose: a task that was already waiting for the lock holds a handle that no longer
     * exists, and the flush task must not write again. The machine goes down next. */
}

int vfs_statfs_at(const char *path, uint32_t *block_size, uint64_t *blocks, uint64_t *used)
{
    if (!mounted) return VE_IO;
    lock();
    int r = fsd_statfs(path, block_size, blocks, used);
    unlock();
    return r;
}

int vfs_statfs(uint32_t *block_size, uint64_t *blocks, uint64_t *used)
{
    return vfs_statfs_at("/", block_size, blocks, used);
}

int vfs_fstatfs(int fd, uint32_t *block_size, uint64_t *blocks, uint64_t *used)
{
    const struct vfile *v = fd_get(fd);
    if (!v) return VE_BADF;
    if (!mounted) return VE_IO;
    lock();
    /* by the handle, not the path: a removed file has none and is still on its volume */
    int r = (v->kind == K_FILE || v->kind == K_DIR) && v->h ? fsd_fstatfs(v->h, block_size, blocks, used)
                                                            : fsd_statfs("/", block_size, blocks, used);
    unlock();
    return r;
}

bool vfs_mounted(void) { return mounted; }
const char *vfs_fsname(void) { return fsd_name; }

/* Close whatever a dead task left open */
void vfs_close_owner(int task_id)
{
    for (int i = 0; i < slots; i++)
        if (slot(i)->kind != K_FREE && slot(i)->owner == task_id) vfs_close(i);
}

/* ---- other disks ---- */
static bool folder_name(const char *s)
{
    if (!*s || !strcmp(s, ".") || !strcmp(s, "..")) return false;
    for (; *s; s++)
        if (*s == '/' || (unsigned char)*s < 0x20 || *s == 0x7f) return false;
    return true;
}

/* Makes the empty folder a volume is mounted on; a name that is taken gets a number. One left over from a
 * power cut is empty and goes; a mount point gives VE_BUSY and a folder with files VE_NOTEMPTY. (call locked) */
static int mount_folder(const char *name, char *at)
{
    const struct fsd_new root = { 0, 0, 0755 };
    int r = fsd_mkdir(VOLUMES_DIR, &root);
    if (r && r != VE_EXIST) return r;
    for (int n = 1; n <= 9; n++) {
        char number[4] = "";
        if (n > 1) ksnprintf(number, sizeof(number), " %d", n);
        ksnprintf(at, VPATH_MAX, VOLUMES_DIR "/%s%s", name, number);
        r = fsd_mkdir(at, &root);
        struct fsd_info m;
        if (r == VE_EXIST && !fsd_stat(at, &m) && m.dir && !fsd_remove(at)) r = fsd_mkdir(at, &root);
        if (r != VE_EXIST) return r;
    }
    return VE_EXIST;
}

int vfs_mount_volume(const struct blockdev *d, const char *name, char *at)
{
    if (!mounted) return VE_IO;
    rmutex_lock(&names);
    lock();
    int r = mount_folder(folder_name(name) ? name : "disk", at);
    if (!r) {
        r = fsd_volume_mount(d, at);
        if (r) fsd_remove(at);
        else {
            tree_generation++;
            fsn_event(at, FSN_CREATE, 0, true);
        }
    }
    unlock();
    rmutex_unlock(&names);
    return r;
}

int vfs_unmount_volume(const char *at)
{
    if (!mounted) return VE_IO;
    rmutex_lock(&names);
    lock();
    size_t n = strlen(at);
    int r = 0;
    for (int i = 0; i < MAX_TASKS && !r; i++)
        if (task_alive(i, tasks[i].serial) && below(tasks[i].cwd, at, n)) r = VE_BUSY;
    for (const struct fifo_use *u = fifos; u && !r; u = u->next)      /* an open pipe holds no handle */
        if (!strcmp(u->volume, at)) r = VE_BUSY;
    if (!r && fsd_wb_volume_at && fsd_wb_volume_at(at) >= 0) {
        /* what waits there goes out first; if it cannot, the volume stays (but a shut one has dropped it) */
        unsigned volume = (unsigned)fsd_wb_volume_at(at);
        /* the second try tells a volume that has shut, whose pages are gone by then, from one that is stuck */
        if (pagecache_wb_volume(volume) && pagecache_wb_volume(volume)) r = VE_IO;
        else pagecache_wb_gone(volume);
    }
    if (!r) {
        pagecache_close_idle_under(at);     /* files kept cached after their last use hold handles */
        r = fsd_volume_unmount(at);
        if (r != VE_BUSY && r != VE_INVAL) {
            fsd_remove(at);
            tree_generation++;
            fsn_event(at, FSN_DELETE, 0, true);
        }
    }
    unlock();
    rmutex_unlock(&names);
    return r;
}

void vfs_disk_event(uint32_t id, bool there)
{
    char at[sizeof(VOLUMES_DIR) + 20];
    ksnprintf(at, sizeof(at), VOLUMES_DIR "/.disk-%u", (unsigned)id);
    fsn_event(at, there ? FSN_CREATE : FSN_DELETE, 0, true);
}

void vfs_mount_point(const char *path, char *mount)
{
    lock();
    strlcpy(mount, mounted ? fsd_mount_point(path) : "/", VPATH_MAX);
    unlock();
}

int vfs_scrub_start(const char *at)
{
    lock();
    int r = mounted ? fsd_scrub_start(at) : VE_NOENT;
    unlock();
    return r;
}

int vfs_scrub_step(unsigned budget, bool *done, struct vfs_scrub_stats *stats)
{
    lock();
    int r = mounted ? fsd_scrub_step(budget, done, stats) : VE_NOENT;
    unlock();
    return r;
}

void vfs_scrub_end(void)
{
    lock();
    fsd_scrub_end();
    unlock();
}

/* ---- several steps under one hold of the lock (fs/vfs_locked.h) ---- */
void vfs_lock(void)   { names_lock(); lock(); }
void vfs_unlock(void) { unlock(); names_unlock(); }
void vfs_lock_io(void)   { lock(); }
void vfs_unlock_io(void) { unlock(); }

/* ---- what a descriptor is of ---- */
uint32_t vfs_node(int fd)
{
    const struct vfile *v = fd_get(fd);
    return v && (v->kind == K_FILE || v->kind == K_DIR) ? v->node : 0;
}

int vfs_path(int fd, char *out)
{
    const struct vfile *v = fd_get(fd);
    if (!v) return VE_BADF;
    if (v->kind != K_DIR && v->kind != K_FILE) return VE_INVAL;
    lock();
    int r = !v->path || v->gone ? VE_NOENT : 0;
    if (!r) strlcpy(out, v->path, VPATH_MAX);
    unlock();
    return r;
}

void vfs_names_hold(void)
{
    task_nokill_enter();                /* a task must not be ended while it holds the mutex */
    names_lock();
}

bool vfs_names_held(void) { return names.owner == current_task && names.owner_serial == current_task->serial; }

void vfs_names_release(void)
{
    while (names.owner == current_task && names.owner_serial == current_task->serial) {
        names_unlock();
        task_nokill_leave();
    }
}

bool vfsl_on_disk(const char *abs)
{
    const char *sub;
    return mounted && route(abs, &sub) == M_DISK;
}

void *vfsl_file(int fd, int *mode)
{
    const struct vfile *v = fd_get(fd);
    if (!mounted || !v || v->kind != K_FILE) return NULL;
    *mode = v->passwd ? v->mode & VO_READ : v->mode;      /* a mapping would change the accounts unnoticed */
    return v->h;
}

void vfsl_mount_point(const char *abs, char *mount) { strlcpy(mount, fsd_mount_point(abs), VPATH_MAX); }

int vfsl_stat(const char *abs, struct vstat *st)
{
    struct fsd_info info;
    int r = fsd_stat(abs, &info);
    if (r) return r;
    memset(st, 0, sizeof(*st));
    st->type = type_of(&info);
    st->size = info.size;
    st->uid = info.uid; st->gid = info.gid; st->mode = info.mode;
    return 0;
}

int vfsl_may_move(char *abs)
{
    struct fsd_info info;
    int r = may_change_entry(abs, true);
    if (!r) r = fsd_stat(abs, &info);
    if (!r && info.dir && !may(&info, 3)) r = VE_ACCES;
    return r;
}

int vfsl_mkdir(const char *abs, uint16_t uid, uint16_t gid, uint16_t mode)
{
    if (sysapp_locked(abs)) return VE_ACCES;
    int r = fsd_mkdir(abs, &(struct fsd_new){ uid, gid, mode });
    if (!r) fsn_event(abs, FSN_CREATE, 0, true);
    return r;
}

int vfsl_chmod(const char *abs, uint16_t mode)
{
    if (sysapp_locked(abs)) return VE_ACCES;
    struct fsd_info info;
    int r = fsd_stat(abs, &info);
    if (!r) r = fsd_setmeta(abs, info.uid, info.gid, mode);
    if (!r) { fifo_refresh(abs); fsn_event(abs, FSN_ATTRIB, 0, info.dir); }
    return r;
}

int vfsl_create(const char *abs, const void *data, uint32_t n, uint16_t uid, uint16_t gid, uint16_t mode)
{
    if (sysapp_locked(abs)) return VE_ACCES;
    struct fsd_info info;
    int r = fsd_stat(abs, &info);                   /* the lock is held: nobody creates it in between */
    if (!r) return VE_EXIST;
    if (r != VE_NOENT) return r;
    void *f;
    if (holds_passwd(abs)) passwd_generation++;
    r = fsd_open(&f, abs, VO_WRITE | VO_CREAT, &(struct fsd_new){ uid, gid, mode });
    if (r) return r;
    int w = fsd_write(f, data, n);
    r = w < 0 ? w : (uint32_t)w != n ? VE_IO : 0;
    int c = fsd_close(f);
    if (!r) r = c;
    if (!r) r = fsd_sync();                         /* promised: on the disk when this returns 0 */
    if (r) fsd_remove(abs);
    else fsn_event(abs, FSN_CREATE, 0, false);
    return r;
}

int vfsl_rename(const char *from, const char *to)
{
    if (sysapp_locked(from) || sysapp_locked(to) || sysapp_parent(from) || sysapp_parent(to)) return VE_ACCES;
    bool dir = is_folder(from);
    uint64_t moved = ino_of(from), replaced = ino_of(to);
    entry_goes(from, to);
    int r = fsd_rename(from, to);
    if (!r) {
        entries_moved(from, to, dir);
        pagecache_unnamed(replaced);
        if (replaced != moved) fifo_unnamed(replaced);
        fifo_refresh(to);
    }
    return r;
}

int vfsl_remove(const char *abs)
{
    if (sysapp_locked(abs) || sysapp_parent(abs)) return VE_ACCES;
    bool dir = is_folder(abs);
    uint64_t gone = ino_of(abs);
    entry_goes(abs, NULL);
    int r = fsd_remove(abs);
    if (!r) { entries_moved(abs, NULL, dir); pagecache_unnamed(gone); fifo_unnamed(gone); }
    return r;
}

const char *vfs_strerror(int err)
{
    switch (err) {
    case VE_NOENT: return "No such file or directory";
    case VE_IO: return "Input/output error";
    case VE_BADF: return "Bad file descriptor";
    case VE_NOMEM: return "Cannot allocate memory";
    case VE_ACCES: return "Permission denied";
    case VE_EXIST: return "File exists";
    case VE_NODEV: return "No such device";
    case VE_NOTDIR: return "Not a directory";
    case VE_ISDIR: return "Is a directory";
    case VE_INVAL: return "Invalid argument";
    case VE_MFILE: return "Too many open files";
    case -27: return "File too large";
    case VE_NOSPC: return "No space left on device";
    case VE_ROFS: return "Read-only file system";
    case VE_BUSY: return "Device or resource busy";
    case VE_XDEV: return "Cannot move between volumes";
    case VE_NAMETOOLONG: return "File name too long";
    case VE_NOTEMPTY: return "Directory not empty";
    case VE_TXTBSY: return "Text file busy";
    case VE_LOOP: return "Too many levels of symbolic links";
    case -75: return "Value too large";
    case -84:
    case -117: return "Filesystem is corrupted";
    case -131: return "Filesystem needs repair";
    default: return "Unknown error";
    }
}
