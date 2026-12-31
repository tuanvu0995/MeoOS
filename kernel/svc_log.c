/* The log of a service that is a program: /var/log/services/<name>/<name>.log, and <name>.log.0 before it.
 *
 * The process gets a terminal of this file's making in place of a real one. What it writes to standard output
 * or standard error collects in a buffer of SVC_LOG_BUF bytes (a write to flash takes tens of milliseconds:
 * one per line would hold a program to a few lines a second). The buffer is appended to the log when it is
 * full, in the writer's own system call; when the service ends; and by init SVC_LOG_DELAY_MS after its first
 * byte, so that a quiet service's lines appear too. Init has that deadline only while something waits: there
 * is no task of its own and nothing polls. Standard input is empty. The limits are in svc_logrule.h; nothing is
 * written when the filesystem is nearly full (as for the system log).
 *
 * Privileges are never raised here: the writer is the process itself, with the rights it has. So each
 * service has a directory of its own that belongs to the user it runs as (init, which is root, makes it
 * before it starts the process), and the files in it are that user's too. A service can therefore alter its
 * own log; init's lines are also in the kernel log. init writes a line of its own into the same files. That
 * is safe in a directory somebody else controls because this filesystem has no symbolic or hard links.
 *
 * A job of the signed-in user ("user = session") runs as one user after another, and what it says is about
 * that user's files. So it has a directory for each of them: /var/log/services/<name>/<uid>/. */
#include "svc.h"
#include "svc_logrule.h"
#include "vfs.h"
#include "ksync.h"
#include "reliab.h"
#include "service.h"

static struct svc_log {
    struct tty tty;
    char name[SVC_FULL_NAME_MAX];
    uint32_t max;                       /* bytes at which the file is renamed */
    uint16_t uid, gid;                  /* whom the directory and the files belong to */
    bool per_user;                      /* a job of the session: the directory <name>/<uid> */
    struct svc_logrule rule;
    char *buf;                          /* SVC_LOG_BUF bytes, allocated at the first start */
    uint32_t have, since;               /* bytes waiting, and the tick at which the first of them came */
} logs[SVC_MAX];                        /* one per slot of the service table */
static struct rmutex lock = RMUTEX_INIT;

void svc_log_path(const char *name, int owner, bool old, char *path, size_t n)
{
    if (owner < 0) ksnprintf(path, n, "%s/%s/%s.log%s", SVC_LOG_DIR, name, name, old ? ".0" : "");
    else ksnprintf(path, n, "%s/%s/%d/%s.log%s", SVC_LOG_DIR, name, owner, name, old ? ".0" : "");
}

static int owner_of(const struct svc_log *l) { return l->per_user ? l->uid : -1; }

static void append(struct svc_log *l, const char *text, uint32_t n)
{
    char path[SVC_LOG_PATH_MAX], old[SVC_LOG_PATH_MAX];
    struct vstat st;
    if (n > l->max) { l->rule.dropped += n - l->max; n = l->max; }
    if (!n || !syslog_fs_has_room()) return;
    svc_log_path(l->name, owner_of(l), false, path, sizeof(path));
    bool exists = !vfs_stat(path, &st);
    if (exists && svc_log_rotates(st.size, n, l->max)) {
        svc_log_path(l->name, owner_of(l), true, old, sizeof(old));
        vfs_remove(old);
        if (vfs_rename(path, old) < 0) vfs_remove(path);
        exists = false;
    }
    int fd = vfs_create(path, VO_WRITE | VO_CREAT | VO_APPEND, 0640);
    if (fd < 0) return;
    vfs_write(fd, text, n);
    vfs_close(fd);
    if (!exists) {
        vfs_chmod(path, 0640);
        if (!current_task->uid) vfs_chown(path, l->uid, l->gid);    /* init made it: hand it to the service */
    }
}

/* Append what waits. The caller holds the lock. */
static void drain(struct svc_log *l)
{
    if (!l->have) return;
    append(l, l->buf, l->have);
    l->have = 0;
}

static void collect(struct svc_log *l, const char *text, uint32_t n)
{
    if (l->have + n > SVC_LOG_BUF) drain(l);
    if (!l->buf || n >= SVC_LOG_BUF) { append(l, text, n); return; }
    bool first = !l->have && n;
    if (first) l->since = ticks;
    memcpy(l->buf + l->have, text, n);
    l->have += n;
    if (first) init_wake();             /* init sets the deadline for it. After 'have': init, which runs at once
                                           or on another core, must find something waiting or it sleeps on */
}

static void log_write(struct svc_log *l, const char *text, uint32_t n)
{
    rmutex_lock(&lock);
    uint32_t before = l->rule.dropped, take = svc_log_admit(&l->rule, ticks, n);
    if (take && before && l->rule.used == take) {       /* a new window after a flood: say what is missing */
        char note[64];
        int len = ksnprintf(note, sizeof(note), "[%u bytes were not logged]\n", (unsigned)before);
        l->rule.dropped -= before;
        collect(l, note, (uint32_t)len);
    }
    collect(l, text, take);
    rmutex_unlock(&lock);
}

void svc_log_flush(int slot)
{
    rmutex_lock(&lock);
    drain(&logs[slot]);
    rmutex_unlock(&lock);
}

uint32_t svc_log_due(void)
{
    uint32_t next = 0;
    for (int i = 0; i < SVC_MAX; i++) {
        if (!logs[i].have) continue;            /* without the lock: a byte that arrives now wakes init again */
        uint32_t age = ticks - logs[i].since;
        if (age >= SVC_LOG_DELAY_MS) svc_log_flush(i);
        else if (!next || SVC_LOG_DELAY_MS - age < next) next = SVC_LOG_DELAY_MS - age;
    }
    return next;
}

static int log_getc(struct tty *t) { return -1; }
static int log_avail(struct tty *t) { return 0; }
static void log_tty_write(struct tty *t, const char *s, int n)
{
    if (n > 0) log_write((struct svc_log *)t->priv, s, (uint32_t)n);
}

/* The directory of one service's log, and what is in it, for its user. Root only: init calls this. */
static void prepare(const struct svc_log *l)
{
    char dir[SVC_LOG_PATH_MAX], file[SVC_LOG_PATH_MAX];
    vfs_mkdir("/var");                  /* each may exist already */
    vfs_mkdir("/var/log");
    vfs_mkdir(SVC_LOG_DIR);
    ksnprintf(dir, sizeof(dir), "%s/%s", SVC_LOG_DIR, l->name);
    /* made with their owner and mode in one step; what is there already is set right below */
    if (l->per_user) {                              /* open to pass through; each user's own one below is not */
        vfs_mkdir_as(dir, 0, 0, 0755);
        vfs_chmod(dir, 0755);
        vfs_chown(dir, 0, 0);
        ksnprintf(dir, sizeof(dir), "%s/%s/%u", SVC_LOG_DIR, l->name, (unsigned)l->uid);
    }
    vfs_mkdir_as(dir, l->uid, l->gid, 0750);
    vfs_chmod(dir, 0750);
    vfs_chown(dir, l->uid, l->gid);
    for (int old = 0; old < 2; old++) {             /* the service may run as another user than before */
        svc_log_path(l->name, owner_of(l), old, file, sizeof(file));
        vfs_chown(file, l->uid, l->gid);
    }
}

struct tty *svc_log_open(int slot, const char *name, uint32_t max, uint16_t uid, uint16_t gid, bool per_user)
{
    struct svc_log *l = &logs[slot];
    rmutex_lock(&lock);
    drain(l);                           /* what an earlier run left belongs to the earlier name */
    if (strcmp(l->name, name)) memset(&l->rule, 0, sizeof(l->rule));
    if (!l->buf) l->buf = kmalloc_owner(SVC_LOG_BUF, OWNER_KERNEL);     /* none: written without a buffer */
    strlcpy(l->name, name, sizeof(l->name));
    l->max = max ? max : SVC_LOG_MAX_DEFAULT;
    l->uid = uid;
    l->gid = gid;
    l->per_user = per_user;
    prepare(l);
    l->tty = (struct tty){ .getc = log_getc, .avail = log_avail, .write = log_tty_write, .priv = l,
                           .term = &l->tty, .pipe = 2 };
    rmutex_unlock(&lock);
    return &l->tty;
}

void svc_log_line(int slot, const char *line)
{
    log_write(&logs[slot], line, (uint32_t)strlen(line));
    svc_log_flush(slot);
}
