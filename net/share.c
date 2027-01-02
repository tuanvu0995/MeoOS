/* Folders shared on the local network (include/share.h, docs/network/sharing.md): the list, who may change it, and the
 * server's service around it. The list is in /etc/shares, for root only, because the hash of a password is as good
 * as the password for who reads it:
 *
 *     on <0|1>
 *     <uid> \t <write 0|1> \t <MD5(user:realm:password)> \t <name> \t <path>        one line for each folder
 *
 * The list holds the folders of one account at a time. The server is the program sharesrv, run by init as the
 * service "sharing" while the switch is on and the list is not empty; every change restarts it. */
#include "share.h"
#include "sharectl.h"
#include "firewall.h"
#include "fw_core.h"
#include "ksync.h"
#include "md5.h"
#include "proc.h"
#include "restrict.h"
#include "sandbox.h"
#include "../kernel/svc.h"
#include "users.h"
#include "vfs.h"

#define SHARE_FILE      "/etc/shares"
#define SHARE_NEW_FILE  "/etc/shares.new"
#define SHARE_SERVICE   "sharing"
#define SHARE_SERVER    "sharesrv"
#define SHARE_APP_FILES "explorer"
#define FILE_MAX        (16 + C3_SHARE_MAX * (C3_SHARE_PATH + C3_SHARE_NAME + 48))

enum { E_PERM = 1, E_NOENT = 2, E_IO = 5, E_NOMEM = 12, E_ACCES = 13, E_FAULT = 14, E_BUSY = 16, E_EXIST = 17, E_INVAL = 22,
       E_NOSPC = 28, E_NAMETOOLONG = 36 };

/* Everything below is read and changed under the lock */
static struct rmutex lock = RMUTEX_INIT;
static struct {
    bool loaded, on;
    int  count;
    uint16_t uid, port;
    int  server;                    /* the task that listens */
    uint32_t serial;
    struct c3_share share[C3_SHARE_MAX];
    char hash[C3_SHARE_MAX][33];
    struct { uint32_t addr, ms; char name[C3_SHARE_NAME]; } visitor[C3_SHARE_VISITORS];
} st;

/* ---- the file ---- */
/* It is root's, and whoever calls is not: each read and write of it is made as root (as fw_apply() does) */
static uint16_t as_root(void)
{
    uint16_t uid = current_task->uid;
    current_task->uid = 0;
    return uid;
}

static char *field(char **line)
{
    char *f = *line;
    if (!f) return NULL;
    char *tab = strchr(f, '\t');
    if (tab) *tab++ = 0;
    *line = tab;
    return f;
}

static void load(void)
{
    if (st.loaded) return;
    st.loaded = true;
    char *text = kmalloc(FILE_MAX + 1);
    uint16_t caller = as_root();
    int fd = text ? vfs_open(SHARE_FILE, VO_READ) : -1, n = 0, got;
    if (fd >= 0) {
        while (n < FILE_MAX && (got = vfs_read(fd, text + n, (uint32_t)(FILE_MAX - n))) > 0) n += got;
        vfs_close(fd);
    }
    current_task->uid = caller;
    if (n > 0) {
        text[n] = 0;
        for (char *line = text, *next; line && *line; line = next) {
            next = strchr(line, '\n');
            if (next) *next++ = 0;
            if (!strncmp(line, "on ", 3)) { st.on = line[3] == '1'; continue; }
            char *uid = field(&line), *write = field(&line), *hash = field(&line), *name = field(&line),
                 *path = field(&line);
            if (!path || st.count == C3_SHARE_MAX || strlen(hash) != 32 || strlen(name) >= C3_SHARE_NAME ||
                strlen(path) >= C3_SHARE_PATH) continue;
            st.uid = (uint16_t)atoi(uid);
            struct c3_share *s = &st.share[st.count];
            s->write = *write == '1';
            strlcpy(s->name, name, sizeof(s->name));
            strlcpy(s->path, path, sizeof(s->path));
            strlcpy(st.hash[st.count++], hash, sizeof(st.hash[0]));
        }
    }
    kfree(text);
    struct user owner;
    if (st.count && user_by_uid(st.uid, &owner)) st.count = 0;     /* the account is gone, and its shares with it */
}

static int save(void)
{
    char *text = kmalloc(FILE_MAX);
    if (!text) return -E_NOMEM;
    int n = ksnprintf(text, FILE_MAX, "on %d\n", st.on);
    for (int i = 0; i < st.count; i++)
        n += ksnprintf(text + n, (size_t)(FILE_MAX - n), "%u\t%d\t%s\t%s\t%s\n", st.uid, st.share[i].write,
                       st.hash[i], st.share[i].name, st.share[i].path);
    uint16_t caller = as_root();
    int fd = vfs_create(SHARE_NEW_FILE, VO_WRITE | VO_CREAT | VO_TRUNC, 0600);
    bool ok = fd >= 0 && vfs_write(fd, text, (uint32_t)n) == n && !vfs_fsync(fd);
    if (fd >= 0) vfs_close(fd);
    ok = ok && !vfs_rename(SHARE_NEW_FILE, SHARE_FILE);
    current_task->uid = caller;
    kfree(text);
    if (ok) return 0;
    st.loaded = false;                      /* what was not saved did not happen: read the file again */
    st.on = false;
    st.count = 0;
    return -E_IO;
}

/* Make the service what the list says. Called after the lock is let go: init may be waiting for a server that is
 * in one of the calls below. */
static void apply(bool run)
{
    int err;
    if (run) {
        svc_request(SVC_ENABLE, SHARE_SERVICE, &err);
        svc_request(SVC_RESTART, SHARE_SERVICE, &err);
    } else {
        svc_request(SVC_DISABLE, SHARE_SERVICE, &err);
        svc_request(SVC_STOP, SHARE_SERVICE, &err);
    }
}

/* ---- who calls ---- */
static bool is_app(const struct proc *p, const char *id) { return p->is_system && !strcmp(p->app_id, id); }

/* System Settings or Files, run by an ordinary account: the one whose folders these are */
static bool may_manage(const struct proc *p)
{
    return (is_app(p, SBX_APP_SETTINGS) || is_app(p, SHARE_APP_FILES)) && current_task->uid;
}

static bool others(void) { return st.count && st.uid != current_task->uid; }

static int find(const char *path)
{
    for (int i = 0; i < st.count; i++)
        if (!strcmp(st.share[i].path, path)) return i;
    return -1;
}

/* A folder of the caller's own, below their home (so no system folder, nor the home itself): nothing hidden on the
 * way, no link */
static long check_folder(const char *path, const struct user *owner)
{
    char abs[VPATH_MAX];
    struct vfs_resolved res;
    struct vstat info;
    if (path[0] != '/' || vfs_realpath("/", path, VFS_NO_LINKS, NULL, abs, &res) || strcmp(abs, path)) return -E_INVAL;
    if (vfs_stat(abs, &info) || info.type != VT_DIR) return -E_NOENT;
    if (info.uid != owner->uid) return -E_ACCES;
    size_t home = strlen(owner->home);
    if (strncmp(abs, owner->home, home) || abs[home] != '/') return -E_PERM;
    for (const char *s = abs; *s; s++)
        if ((s[0] == '/' && s[1] == '.') || *s == '\t' || *s == '\n') return -E_PERM;
    return 0;
}

/* One of the two folders lies in the other. Shares must not: the outer one's password and access would reach the
 * inner one's files. */
static bool nested(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    return la < lb ? !strncmp(a, b, la) && b[la] == '/' : !strncmp(a, b, lb) && a[lb] == '/';
}

static bool overlaps(const char *path)
{
    for (int i = 0; i < st.count; i++)
        if (nested(st.share[i].path, path)) return true;
    return false;
}

/* The folder's own name, as it goes into an address and a realm, made unique among the shares */
static void give_name(const char *path, char *name)
{
    char base[C3_SHARE_NAME - 4];
    const char *slash = strrchr(path, '/');
    strlcpy(base, slash ? slash + 1 : path, sizeof(base));
    for (char *c = base; *c; c++)
        if ((uint8_t)*c < 32 || *c == '"' || *c == '\\') *c = '-';
    strlcpy(name, base, C3_SHARE_NAME);
    for (int n = 2, i = 0; i < st.count; i++)
        if (!strcmp(st.share[i].name, name)) {
            ksnprintf(name, C3_SHARE_NAME, "%s-%d", base, n++);
            i = -1;
        }
}

/* ---- for the top bar (include/sharectl.h) ---- */
bool share_listening(uint16_t uid) { return st.count && st.uid == uid && st.server && task_alive(st.server, st.serial); }

void share_snapshot(uint16_t uid, struct c3_share_view *v)
{
    memset(v, 0, sizeof(*v));
    struct user me;
    if (!user_by_uid(uid, &me)) strlcpy(v->user, me.name, sizeof(v->user));
    rmutex_lock(&lock);
    load();
    if (!st.count || st.uid == uid) {
        v->on = st.on;
        v->count = (uint8_t)st.count;
        v->port = st.server && task_alive(st.server, st.serial) ? st.port : 0;
        memcpy(v->share, st.share, sizeof(st.share[0]) * (size_t)st.count);
        for (int i = 0; i < C3_SHARE_VISITORS; i++) {
            v->visitor[i].addr = st.visitor[i].addr;
            v->visitor[i].seconds_ago = (ticks - st.visitor[i].ms) / TICK_HZ;
            strlcpy(v->visitor[i].name, st.visitor[i].name, sizeof(v->visitor[i].name));
        }
    }
    rmutex_unlock(&lock);
}

static void stop_task(void *arg)
{
    rmutex_lock(&lock);
    load();
    st.on = false;
    save();
    rmutex_unlock(&lock);
    apply(false);
}

void share_stop_all(void) { task_create("share-stop", stop_task, NULL, 8192, 2, NULL); }

/* ---- the calls ---- */
static long sys_get(struct proc *p, const uint64_t *a)
{
    if (!may_manage(p)) return -E_ACCES;
    struct c3_share_view *v = kmalloc(sizeof(*v));
    if (!v) return -E_NOMEM;
    share_snapshot(current_task->uid, v);
    long r = copy_to_user(p, a[0], v, sizeof(*v)) ? -E_FAULT : 0;
    kfree(v);
    return r;
}

static long sys_put(struct proc *p, const uint64_t *a)
{
    if (!may_manage(p)) return -E_ACCES;
    char path[C3_SHARE_PATH], password[C3_SHARE_PASSWORD_MAX + 2] = "";
    long n = strncpy_from_user(p, path, a[0], sizeof(path));
    if (n < 0) return n;
    if (n >= (long)sizeof(path)) return -E_NAMETOOLONG;
    if (a[2]) {
        n = strncpy_from_user(p, password, a[2], sizeof(password));
        if (n < 0) return n;
    }
    size_t len = strlen(password);
    struct user me;
    long r = user_by_uid(current_task->uid, &me) ? -E_PERM :
             len && (len < C3_SHARE_PASSWORD_MIN || len > C3_SHARE_PASSWORD_MAX) ? -E_INVAL : check_folder(path, &me);
    bool run = false;
    if (!r) {
        rmutex_lock(&lock);
        load();
        int i = find(path);
        r = others() ? -E_BUSY : i < 0 && !len ? -E_INVAL :
            i < 0 && overlaps(path) ? -E_EXIST :
            i < 0 && st.count == C3_SHARE_MAX ? -E_NOSPC : 0;
        if (!r) {
            if (i < 0) {
                memset(&st.share[st.count], 0, sizeof(st.share[0]));
                strlcpy(st.share[st.count].path, path, sizeof(st.share[0].path));
                give_name(path, st.share[st.count].name);
                i = st.count++;
                st.on = true;                                   /* sharing a folder means: now */
            }
            st.uid = current_task->uid;
            st.share[i].write = a[1] != 0;
            if (len) {
                char secret[sizeof(me.name) + sizeof(C3_SHARE_REALM) + C3_SHARE_NAME + sizeof(password)];
                int s = ksnprintf(secret, sizeof(secret), "%s:%s%s:%s", me.name, C3_SHARE_REALM, st.share[i].name,
                                  password);
                md5_hex(secret, (size_t)s, st.hash[i]);
                memset(secret, 0, sizeof(secret));
            }
            r = save();
            run = !r && st.on;
        }
        rmutex_unlock(&lock);
    }
    memset(password, 0, sizeof(password));
    if (run) apply(true);
    return r;
}

static void drop(int i)
{
    for (st.count--; i < st.count; i++) {
        st.share[i] = st.share[i + 1];
        memcpy(st.hash[i], st.hash[i + 1], sizeof(st.hash[0]));
    }
}

static long sys_remove(struct proc *p, const uint64_t *a)
{
    if (!may_manage(p)) return -E_ACCES;
    char path[C3_SHARE_PATH];
    long n = strncpy_from_user(p, path, a[0], sizeof(path));
    if (n < 0) return n;
    rmutex_lock(&lock);
    load();
    int i = others() ? -1 : find(path);
    long r = -E_NOENT;
    if (i >= 0) {
        drop(i);
        r = save();
    }
    bool run = st.on && st.count;
    rmutex_unlock(&lock);
    if (!r) apply(run);
    return r;
}

static long sys_enable(struct proc *p, const uint64_t *a)
{
    if (!may_manage(p)) return -E_ACCES;
    rmutex_lock(&lock);
    load();
    long r = others() ? -E_BUSY : 0;
    if (!r) {
        st.on = a[0] != 0;
        r = save();
    }
    bool run = st.on && st.count;
    rmutex_unlock(&lock);
    if (!r) apply(run);
    return r;
}

/* A folder that was deleted, renamed or given away since it was shared cannot be served, and the server could not
 * confine itself with it in the list: it is shared no longer, the others are. */
static void drop_unusable(const struct user *owner)
{
    int before = st.count;
    for (int i = 0; i < st.count; ) {
        bool bad = check_folder(st.share[i].path, owner) != 0;
        for (int j = 0; j < i; j++) bad |= nested(st.share[j].path, st.share[i].path);
        if (bad) drop(i);
        else i++;
    }
    if (st.count != before) save();
}

/* The server, before it confines itself: still root */
static long sys_config(struct proc *p, const uint64_t *a)
{
    if (!is_app(p, SHARE_SERVER) || current_task->uid) return -E_ACCES;
    struct c3_share_config *c = kmalloc(sizeof(*c));
    if (!c) return -E_NOMEM;
    memset(c, 0, sizeof(*c));
    rmutex_lock(&lock);
    load();
    struct user owner;
    if (st.on && st.count && !user_by_uid(st.uid, &owner)) {
        drop_unusable(&owner);
        c->uid = owner.uid;
        c->gid = owner.gid;
        c->count = (uint8_t)st.count;
        strlcpy(c->user, owner.name, sizeof(c->user));
        memcpy(c->share, st.share, sizeof(st.share[0]) * (size_t)st.count);
        memcpy(c->hash, st.hash, sizeof(st.hash[0]) * (size_t)st.count);
    }
    rmutex_unlock(&lock);
    long r = copy_to_user(p, a[0], c, sizeof(*c)) ? -E_FAULT : 0;
    memset(c, 0, sizeof(*c));
    kfree(c);
    return r;
}

/* The opening ends with the server's task, however it ends */
static long sys_ready(struct proc *p, const uint64_t *a)
{
    if (!is_app(p, SHARE_SERVER) || p->restrict_level != PROC_SERVER || !a[0] || a[0] > 65535) return -E_ACCES;
    rmutex_lock(&lock);
    st.port = (uint16_t)a[0];
    st.server = current_task->id;
    st.serial = current_task->serial;
    fw_service_open(SHARE_SERVICE, FW_PROTO_TCP, st.port, true);
    rmutex_unlock(&lock);
    return 0;
}

static long sys_visit(struct proc *p, const uint64_t *a)
{
    if (!is_app(p, SHARE_SERVER) || p->restrict_level != PROC_SERVER) return -E_ACCES;
    rmutex_lock(&lock);
    if (a[1] < (uint64_t)st.count) {
        int i = 0;                      /* the same address and share move to the front; the oldest falls off */
        while (i < C3_SHARE_VISITORS - 1 && st.visitor[i].addr &&
               (st.visitor[i].addr != (uint32_t)a[0] || strcmp(st.visitor[i].name, st.share[a[1]].name))) i++;
        memmove(st.visitor + 1, st.visitor, sizeof(st.visitor[0]) * (size_t)i);
        st.visitor[0].addr = (uint32_t)a[0];
        st.visitor[0].ms = ticks;
        strlcpy(st.visitor[0].name, st.share[a[1]].name, sizeof(st.visitor[0].name));
    }
    rmutex_unlock(&lock);
    return 0;
}

SYSCALL(C3_share_get, PERM_NONE, sys_get);
SYSCALL(C3_share_put, PERM_NONE, sys_put);
SYSCALL(C3_share_remove, PERM_NONE, sys_remove);
SYSCALL(C3_share_enable, PERM_NONE, sys_enable);
SYSCALL(C3_share_config, PERM_NONE, sys_config);
SYSCALL(C3_share_ready, PERM_NONE, sys_ready);
SYSCALL(C3_share_visit, PERM_NONE, sys_visit);
