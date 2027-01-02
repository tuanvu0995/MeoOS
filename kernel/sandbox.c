/* Permission sandbox, kernel side (include/sandbox.h, docs/security/sandbox-design.md): the hooks of the system call
 * gate (include/perm.h), which app a process is, the first-use prompt, saving the grants, the app table at
 * boot, per-user app data folders, and the "sandbox" shell command.
 *
 * Enforcement happens in one place: the system call gate (proc/syscall.c) calls perm_check() for the class of
 * a call and perm_check_path() for every path. Only user processes are checked; kernel tasks (the shell,
 * services, built-in commands) are the system. A process is the app its loader said it is (struct proc:
 * app_id, is_system); what the sandbox knows about it hangs off proc.sandbox (struct sbx_proc).
 *
 * The functions here trust their caller: they are for kernel code. The system calls that expose them to
 * processes (kernel/sandbox_sys.c) decide who may call what. */
#include "c3os.h"
#include "sandbox.h"
#include "compose_gate.h"
#include "users.h"
#include "session.h"
#include "shell.h"
#include "win.h"
#include "proc.h"
#include "pkg.h"
#include "settings.h"
#include "c3os_syscall.h"
#include "pathbuf.h"

/* ---- seams to work that is not merged yet: used when present, harmless when absent ----
 * Both come with the login work (include/session.h, include/users.h). Without it the prompt is shown
 * whenever the display runs, and the accounts are read from /etc/passwd (each_home). */
__attribute__((weak)) int session_state(void);                  /* 1 = SESSION_ACTIVE: signed in and not locked */
__attribute__((weak)) bool pkg_signer_is_vendor(const char *id);   /* packages: was the installed package signed with the vendor's key? */
__attribute__((weak)) int session_uid(void);                    /* the user signed in on the screen */
/* packages: the libraries an installed app may use, and a number that changes with what is installed */
__attribute__((weak)) int pkg_dependencies(const char *app_id, char ids[][PKG_ID_MAX], int max);
__attribute__((weak)) uint32_t pkg_generation(void);
__attribute__((weak)) bool pkg_is_library(const char *id);
__attribute__((weak)) int user_at(int index, struct user *u);   /* accounts by index */
#define SESSION_NONE_VALUE   0      /* SESSION_NONE: nobody is signed in */
#define SESSION_ACTIVE_VALUE 1

/* What the sandbox keeps per sandboxed process (proc.sandbox) */
struct sbx_proc {
    int  app;               /* slot in the app table */
    int  uid;               /* the user running it: grants are per user */
    char home[48];          /* home folder of the user running it: a process never changes its user */
    bool     deps_known;    /* the libraries of the app, as of this generation of what is installed */
    uint8_t  ndeps;
    uint32_t deps_gen;
    char     deps[SBX_DEPS_MAX][PKG_ID_MAX];
};

/* Locking (docs/security/sandbox-design.md, "Locking"):
 *   - The tables (apps, grants, the question queue: kernel/sandbox_core.c) are only touched with interrupts
 *     masked, which on several cores is the kernel lock (docs/kernel/smp.md): TABLE_LOCK .. TABLE_UNLOCK, table work
 *     only, never a sleep, file access, kprintf or a call into another module in between. Checks on the system
 *     call path take it for one lookup.
 *   - store_lock serializes writing the grant file, so that the newest state is the one that lands. It is
 *     held across the disk write and by nothing else; no check ever waits for it.
 * Order: store_lock, then the VFS's own lock inside the file calls; the table lock is always innermost. */
#define TABLE_LOCK()   irq_state_t table_irq_ = arch_irq_save()
#define TABLE_UNLOCK() arch_irq_restore(table_irq_)
static struct rmutex store_lock = RMUTEX_INIT;      /* usable from boot */

/* The lookups, each one a table section of its own (inside TABLE_LOCK they nest, which costs nothing) */
static int  t_find(const char *id)                        { TABLE_LOCK(); int r = sbx_core_find(id); TABLE_UNLOCK(); return r; }
static int  t_info(int app, int uid, struct sbx_app_info *out) { TABLE_LOCK(); int r = sbx_core_info(app, uid, out); TABLE_UNLOCK(); return r; }
static int  t_check(int app, int uid, int perm)           { TABLE_LOCK(); int r = sbx_core_check(app, uid, perm); TABLE_UNLOCK(); return r; }
static bool t_gpu_file(int app, int uid, const char *abs) { TABLE_LOCK(); bool r = sbx_core_gpu_file(app, uid, abs); TABLE_UNLOCK(); return r; }
static bool t_net_file(int app, int uid, const char *abs) { TABLE_LOCK(); bool r = sbx_core_net_file(app, uid, abs); TABLE_UNLOCK(); return r; }
static int  t_origin(int app)                             { TABLE_LOCK(); int r = sbx_core_origin(app); TABLE_UNLOCK(); return r; }
static int  t_count(void)                                 { TABLE_LOCK(); int r = sbx_core_count(); TABLE_UNLOCK(); return r; }
static bool t_is(int app, const char *id)                 { TABLE_LOCK(); bool r = sbx_core_is(app, id); TABLE_UNLOCK(); return r; }
static bool t_developer(int uid)                          { TABLE_LOCK(); bool r = sbx_core_developer(uid); TABLE_UNLOCK(); return r; }
static int  t_path(int app, int uid, const char *abs, const char *home, bool write)
{
    TABLE_LOCK();                       /* a handful of string comparisons on a path of at most VPATH_MAX bytes */
    int r = sbx_core_path(app, uid, abs, home, write);
    TABLE_UNLOCK();
    return r;
}

/* ---- change notification ----
 * Inside a table section the core only reports that what a user allowed an app changed (sbx_core_on_change); the
 * report is noted in a small batch that belongs to the caller. The subscribers are called after the section,
 * with no lock held, in the task that made the change (contract: sbx_on_change() in sandbox.h). An operation
 * that would produce more reports than a batch holds stops, the batch is passed on, and the operation is called
 * again: MUTATE() does that, so no change goes unreported however many users an app has. */
#define CHANGE_BATCH 8
struct change  { char id[32]; int uid; uint32_t was, now; };
struct changes { int n; struct change c[CHANGE_BATCH]; };

static sbx_change_fn watchers[SBX_MAX_WATCHERS];
static struct changes *collecting;          /* the batch of the task inside the table section, or NULL */

int sbx_on_change(sbx_change_fn cb)
{
    int r = -1;
    TABLE_LOCK();
    for (int i = 0; r && i < SBX_MAX_WATCHERS; i++)
        if (!watchers[i]) { watchers[i] = cb; r = 0; }
    TABLE_UNLOCK();
    return r;
}

/* The core's listener: called inside the table section, takes a note and nothing else */
static void changed(const char *id, int uid, uint32_t was, uint32_t now)
{
    struct changes *ch = collecting;
    if (!ch || ch->n >= CHANGE_BATCH) return;           /* cannot happen: the core was told how much room there is */
    struct change *c = &ch->c[ch->n++];
    strlcpy(c->id, id, sizeof(c->id));
    c->uid = uid; c->was = was; c->now = now;
}

/* Outside any section: one call per permission whose "allowed" changed */
static void tell(const struct changes *ch)
{
    for (int k = 0; k < ch->n; k++) {
        const struct change *c = &ch->c[k];
        for (int p = 0; p < SBX_COUNT; p++) {
            if (!((c->was ^ c->now) & SBX_BIT(p))) continue;
            for (int i = 0; i < SBX_MAX_WATCHERS; i++)
                if (watchers[i]) watchers[i](c->id, c->uid, p, (c->now & SBX_BIT(p)) != 0);
        }
    }
}

/* Run a table operation that may change grants: r = expr inside a table section, as often as it takes */
#define MUTATE(r, expr) do { \
        struct changes ch_; \
        do { \
            TABLE_LOCK(); \
            ch_.n = 0; collecting = &ch_; sbx_core_change_room(CHANGE_BATCH); \
            (r) = (expr); \
            collecting = NULL; sbx_core_change_room(-1); \
            TABLE_UNLOCK(); \
            tell(&ch_); \
        } while ((r) == SBX_E_AGAIN); \
    } while (0)

static volatile bool ready;
static volatile uint32_t version = 1;
static uint32_t logged[SBX_MAX_APPS];       /* denials already reported in the system log, per app */

/* ---- acting as root: the grant file and the app folders belong to the system ---- */
static uint16_t root_enter(void)
{
    uint16_t uid = current_task->uid;
    current_task->uid = 0;
    return uid;
}

static void root_leave(uint16_t uid) { current_task->uid = uid; }

/* ---- users and their folders ----
 * home_of_uid() is the one function that knows where a user's home is. Everything else (the app data folder,
 * Documents, Downloads, Desktop) is derived from it by sbx_user_dir(). */
static int home_of_uid(uint16_t uid, char *out, size_t max)
{
    struct user u;
    uint16_t me = root_enter();
    int r = user_by_uid(uid, &u);
    root_leave(me);
    out[0] = 0;
    if (r) return -1;
    strlcpy(out, u.home, max);
    return 0;
}

/* Call fn for the home folder of every account. Stops at the first non-zero result. */
static int each_home(int (*fn)(const char *home, void *arg), void *arg)
{
    int r = 0;
    if (user_at) {
        struct user u;
        for (int i = 0; !r && user_at(i, &u) == 0; i++) r = fn(u.home, arg);
        return r;
    }
    /* FALLBACK until user_at() exists (login work): the sixth field of every /etc/passwd line */
    char *buf = kmalloc(4096);
    if (!buf) return VE_NOMEM;
    int n = file_read("/etc/passwd", buf, 4095);
    buf[n > 0 ? n : 0] = 0;
    for (char *line = buf; !r && *line; ) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        char *f = line;
        for (int k = 0; f && k < 5; k++) { f = strchr(f, ':'); if (f) f++; }
        if (f) {
            char *e = strchr(f, ':');
            if (e) *e = 0;
            if (*f) r = fn(f, arg);
        }
        if (!nl) break;
        line = nl + 1;
    }
    kfree(buf);
    return r;
}

/* ---- the grant file ---- */
/* Write the grants to the disk: 0, or a negative VE_* code. Changes take effect in memory at once whether or
 * not this works; store_dirty then remembers that the file is behind, and every later change (and every call
 * that reports to the installer) writes again. A run of failures is logged once. */
static bool store_dirty, save_failing;

static int save(void)
{
    static uint8_t buf[SBX_STORE_MAX];                  /* both used under store_lock only */
    static struct sbx_store_rec recs[SBX_STORE_RECS];
    uint16_t me = root_enter();
    rmutex_lock(&store_lock);
    store_dirty = true;
    size_t count;
    {
        TABLE_LOCK();                                   /* the records as they are; formatting, checksum and the */
        count = sbx_core_snapshot(recs, SBX_STORE_RECS);    /* disk come after the section */
        TABLE_UNLOCK();
    }
    size_t n = sbx_core_format(recs, count, buf, sizeof(buf));
    int fd = n ? vfs_open(SBX_STORE_PATH ".new", VO_WRITE | VO_CREAT | VO_TRUNC) : VE_NOSPC;
    int r = fd;
    if (fd >= 0) {
        vfs_chmod(SBX_STORE_PATH ".new", 0600);
        r = vfs_write(fd, buf, (uint32_t)n);
        int c = vfs_close(fd);
        if (r == (int)n) r = c; else if (r >= 0) r = VE_NOSPC;
        /* the rename replaces the old file in one step: a power cut leaves the old or the new one, never half */
        if (r >= 0) r = vfs_rename(SBX_STORE_PATH ".new", SBX_STORE_PATH);
        if (r < 0) vfs_remove(SBX_STORE_PATH ".new");
        else r = vfs_sync();                    /* a grant that was taken away must stay away */
    }
    if (r >= 0) store_dirty = false;
    bool first_failure = r < 0 && !save_failing;
    save_failing = r < 0;
    rmutex_unlock(&store_lock);
    root_leave(me);
    if (first_failure) kprintf("[sandbox] cannot save grants: %s (kept in memory, saved at the next change)\n", vfs_strerror(r));
    return r < 0 ? r : 0;
}

/* The file on disk is in step with memory: 0, after writing it if it was behind */
static int flush(void) { return store_dirty ? save() : 0; }

/* ---- the app table at boot: system apps from the image, installed apps from /data/apps ---- */

/* The manifest of a program file (result codes: sbx_elf_manifest() in sandbox.h). A file that cannot be opened
 * or read is SBX_E_FILE, never "declares nothing". No shared buffer: several tasks may read manifests at the
 * same time (install checks run without the lock). */
static int read_at(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    int fd = (int)(intptr_t)ctx;
    return vfs_seek(fd, (int64_t)off, 0) < 0 || vfs_read(fd, buf, n) != (int)n;
}

static int file_manifest(const char *path, struct sbx_manifest *m)
{
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return SBX_E_FILE;
    uint8_t *scratch = kmalloc(SBX_NOTE_SEGMENT_MAX);
    int r = scratch ? sbx_elf_manifest(read_at, (void *)(intptr_t)fd, scratch, SBX_NOTE_SEGMENT_MAX, m) : SBX_E_FILE;
    kfree(scratch);
    vfs_close(fd);
    return r;
}

/* What the installer recorded under `key` ("name=" ...) in pkg.info, or nothing */
static void installed_field(const char *id, const char *key, char *out, size_t max)
{
    char text[321];
    PATH_BUF(path);
    if (!path) return;
    out[0] = 0;
    ksnprintf(path, VPATH_MAX, "%s/%s/pkg.info", SBX_APP_ROOT, id);
    int n = file_read(path, text, sizeof(text) - 1);
    if (n <= 0) return;
    text[n] = 0;
    for (char *line = text; line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        size_t kl = strlen(key);
        if (strncmp(line, key, kl)) continue;
        size_t len = strcspn(line + kl, "\n");
        if (len >= max) len = max - 1;
        memcpy(out, line + kl, len);
        out[len] = 0;
        return;
    }
}

static void installed_name(const char *id, char *out, size_t max) { installed_field(id, "name=", out, max); }

/* A shared library is no app: nothing of it runs as itself, so it has no permissions and no Privacy row */
static bool installed_library(const char *id)
{
    char abi[8];
    installed_field(id, "library=", abi, sizeof(abi));
    return abi[0] && strcmp(abi, "0");
}

/* First party or third party: the one place that asks. Only an installed package can be the vendor's, and
 * only on the installer's word; without the packages work everything is third party. */
static bool vendor_signed(const char *id) { return pkg_signer_is_vendor && pkg_signer_is_vendor(id); }

/* The jit declaration of an installed app (SBX_JIT_FILE) into text[SBX_JIT_BYTES + 1]: its length, or 0 when
 * there is none or it cannot be read. Too long reads as SBX_JIT_BYTES + 1, which sbx_jit_*() refuse. */
static size_t jit_file(const char *id, char *text)
{
    PATH_BUF(path);
    if (!path) return 0;
    ksnprintf(path, VPATH_MAX, "%s/%s/%s", SBX_APP_ROOT, id, SBX_JIT_FILE);
    int n = file_read(path, text, SBX_JIT_BYTES + 1);
    return n > 0 ? (size_t)n : 0;
}

static bool jit_declared(const char *id)
{
    char *text = kmalloc(SBX_JIT_BYTES + 1);
    bool r = text && sbx_jit_declares(text, jit_file(id, text));
    kfree(text);
    return r;
}

/* What the files of an installed app say. Reading them is file I/O and is done before the sandbox lock is
 * taken, so that no disk access and no call into the installer happens under it. */
struct installed { struct sbx_manifest m; bool have, vendor, jit; char name[32]; };

static void read_installed(const char *id, struct installed *in)
{
    PATH_BUF(path);
    if (!path) { memset(in, 0, sizeof(*in)); return; }  /* as for an app that cannot be read */
    ksnprintf(path, VPATH_MAX, "%s/%s/app.elf", SBX_APP_ROOT, id);
    int r = file_manifest(path, &in->m);
    if (r && r != SBX_E_NONE) kprintf("[sandbox] %s: no usable manifest (error %d), it may ask for nothing\n", id, r);
    in->have = r == 0;
    in->vendor = vendor_signed(id);
    in->jit = jit_declared(id);
    installed_name(id, in->name, sizeof(in->name));
}

static int register_as_locked(const char *id, const struct installed *in);

/* Put an installed app into the table, or take its current manifest if it is there (an upgrade: grants stay,
 * cut down to the new manifest). Table work only: call with the lock held (or from ensure()). */
static int register_as(const char *id, const struct installed *in)
{
    int h;
    MUTATE(h, register_as_locked(id, in));
    return h;
}

static int register_as_locked(const char *id, const struct installed *in)
{
    int h = sbx_core_find(id);
    if (h >= 0 && sbx_core_installed(h)) {
        if (!sbx_core_sandboxed(h)) return SBX_E_ID;
        /* the origin before the manifest: a vendor app may keep restricted grants */
        if (sbx_core_jit(h, in->jit) == SBX_E_AGAIN || sbx_core_trust(h, in->vendor) == SBX_E_AGAIN ||
            sbx_core_refresh(h, in->have ? &in->m : NULL) == SBX_E_AGAIN)
            return SBX_E_AGAIN;
    } else {
        h = sbx_core_register(id, in->name, id, in->have ? &in->m : NULL, false);
        if (h >= 0 && (sbx_core_jit(h, in->jit) == SBX_E_AGAIN || sbx_core_trust(h, in->vendor) == SBX_E_AGAIN))
            return SBX_E_AGAIN;
    }
    if (h >= 0) version++;
    return h;
}

static int register_installed(const char *id)
{
    struct installed in;
    read_installed(id, &in);
    return register_as(id, &in);
}

static void ensure(void)
{
    static volatile bool started;
    if (ready) return;
    irq_state_t f = arch_irq_save();
    bool mine = !started;
    started = true;
    arch_irq_restore(f);
    if (!mine) { while (!ready) task_sleep(1); return; }

    sbx_core_on_change(changed);
    uint16_t me = root_enter();
    const struct sysapp *sa;
    for (int i = 0; (sa = sysimg_at(i)) != NULL; i++) {     /* the image is asked outside the table section */
        TABLE_LOCK();
        int h = sbx_core_register(sa->name, NULL, NULL, NULL, true);
        TABLE_UNLOCK();
        if (h < 0) kprintf("[sandbox] %s: no room in the app table (error %d)\n", sa->name, h);
    }
    int d = vfs_opendir(SBX_APP_ROOT);
    struct vdirent de;
    while (d >= 0 && vfs_readdir(d, &de) == 1)
        if (de.type == VT_DIR && sbx_id_ok(de.name) && !sysimg_find(de.name) && !installed_library(de.name))
            register_installed(de.name);
    if (d >= 0) vfs_close(d);
    static uint8_t buf[SBX_STORE_MAX + 1];
    int n = file_read(SBX_STORE_PATH, buf, sizeof(buf));
    root_leave(me);
    int loaded = 0;
    if (n > 0) {
        TABLE_LOCK();
        loaded = sbx_core_load(buf, (size_t)n);
        TABLE_UNLOCK();
    }
    if (loaded < 0) {
        kprintf("[sandbox] %s is damaged and was ignored: apps will ask again\n", SBX_STORE_PATH);
        store_dirty = true;                             /* the file does not say what memory says: rewrite it */
    }
    ready = true;
}

/* ---- identity ---- */
static int handle_of(const struct proc *p)
{
    if (p->is_system) return SBX_APP_SYSTEM;
    const struct sbx_proc *s = p->sandbox;
    /* A sandboxed process without a slot gets nothing, not everything. The same holds for a process whose app
     * was removed while it ran: its slot may belong to another app by now. */
    if (!s) return SBX_APP_NONE;
    TABLE_LOCK();
    /* and a developer tool whose user has switched Developer off since it started */
    bool mine = t_is(s->app, p->app_id) && (!proc_is_developer(p) || t_developer(s->uid));
    TABLE_UNLOCK();
    return mine ? s->app : SBX_APP_NONE;
}

enum app_origin app_origin_of(const struct proc *p)
{
    return p->is_system ? APP_ORIGIN_SYSTEM : (enum app_origin)t_origin(handle_of(p));
}

enum app_origin app_origin_of_id(const char *app_id)
{
    ensure();
    return (enum app_origin)t_origin(t_find(app_id));
}

int sbx_current(void)
{
    const struct proc *p = !irq_nesting && current_task ? current_task->proc : NULL;
    return p ? handle_of(p) : SBX_APP_SYSTEM;
}

int sbx_home(char *out, int max)
{
    const struct proc *p = proc_current();
    if (p && p->sandbox) return (int)strlcpy(out, ((const struct sbx_proc *)p->sandbox)->home, (size_t)max);
    char home[48];
    home_of_uid(current_task->uid, home, sizeof(home));
    return (int)strlcpy(out, home, (size_t)max);
}

/* An installed app (as opposed to a loose program run by its path): its program is SBX_APP_ROOT/<id>/app.elf */
static bool installed_exe(const struct proc *p)
{
    size_t n = strlen(SBX_APP_ROOT);
    return !strncmp(p->exe, SBX_APP_ROOT, n) && p->exe[n] == '/';
}

/* Create <home>/.appdata/<id> as the calling user: the folder is theirs and closed to other users */
static void make_own_dir(char *dir)
{
    char *slash = strrchr(dir, '/');
    *slash = 0;
    vfs_mkdir_mode(dir, 0700);
    *slash = '/';
    vfs_mkdir_mode(dir, 0700);
}

int sbx_own_dir(char *out, int max)
{
    const struct proc *p = proc_current();
    const struct sbx_proc *s = p ? p->sandbox : NULL;
    return s ? sbx_user_dir(s->home, SBX_DIR_OWN, p->app_id, out, (size_t)max) : -1;
}

int sbx_app_dir(char *out, int max)
{
    int n = sbx_own_dir(out, max);
    if (n > 0) make_own_dir(out);
    return n;
}

/* ---- the first-use prompt ----
 * Questions wait in a small queue (rules and bookkeeping: sbx_pq_* in kernel/sandbox_core.c); the first one is
 * on the screen. The asking process waits in prompt() and polls; the prompt app (the system app permd,
 * rust/c3apps/src/apps/permd.rs) picks the question up with sbx_prompt_wait(), shows it in a window of its own
 * and answers with sbx_prompt_answer(). permd is started when there is a question and ends when there is none:
 * no process and no memory while nobody asks. No lock is held while the user thinks; one app holds at most one
 * place, gives way to others after 30 s and is kept quiet after two unanswered questions, so it cannot block
 * or flood the prompts of others. The queue is touched with interrupts off only. */
#define PROMPT_TIMEOUT_MS 150000    /* an asker never waits longer, whatever the queue does */
#define PROMPT_SPAWN_MS   4000      /* permd gets this long to appear before it is started again */
#define PROMPT_SPAWNS     3

static sem_t req_sem;

/* What the prompt app was last given to show: the answer must be for exactly this */
static struct { uint32_t serial; int app, uid, perm; char id[32]; } shown;

static bool session_active(void) { return !session_state || session_state() == SESSION_ACTIVE_VALUE; }

/* Is `uid` the user at the screen? (Without the login work there is one screen and no session to compare.) */
static bool at_screen(int uid) { return !session_uid || session_uid() == uid; }

/* Can that user be asked right now? Not without a display, never while the screen is locked or nobody is
 * signed in, and never on somebody else's session: a question is only ever shown to the user it is about.
 * Otherwise it waits for the next use (not answered, and not allowed). */
static bool can_ask(int uid) { return session_active() && at_screen(uid) && win_available(); }

static int set_locked(int app, int uid, int perm, bool allow)
{
    int r = sbx_core_set(app, uid, perm, allow);
    if (!r) version++;
    return r;
}

static int set_grant(int app, int uid, int perm, bool allow)
{
    int r;
    MUTATE(r, set_locked(app, uid, perm, allow));
    if (!r) save();
    return r;
}

/* The prompt app and nothing else: the program "permd" of the read-only system image, loaded by its full path
 * there. No name search is involved, so no package, installed app or file of that name can be started in its
 * place (it runs as root). */
static void prompt_app_task(void *arg)
{
    char *av[] = { SBX_APP_PROMPT, NULL };
    proc_exec("/system/apps/" SBX_APP_PROMPT, 1, av);
}

/* Is the real prompt app running? A process counts only if the loader marked it as a system app. */
static bool prompt_app_running(void)
{
    bool found = false;
    TABLE_LOCK();                       /* the task table under the kernel lock: see perm_proc_exit() */
    for (int i = 1; i < MAX_TASKS && !found; i++) {
        const struct proc *q = tasks[i].proc;
        found = q && q->is_system && tasks[i].state != T_FREE && tasks[i].state != T_ZOMBIE && !strcmp(q->app_id, SBX_APP_PROMPT);
    }
    TABLE_UNLOCK();
    return found;
}

static void prompt_app_start(void)
{
    if (!sysimg_find(SBX_APP_PROMPT)) return;           /* an image without it: nobody can be asked */
    /* As root, not as the asking user: the task would otherwise carry the asker's user id, and that user's
     * shell could end it while its question is on the screen. Only this task's own record changes, for the
     * length of one kernel call; no user code of the app runs meanwhile, and its other threads are tasks with
     * their own user id. (Not marked essential: root can still end a prompt that hangs.) */
    uint16_t asker = root_enter(), asker_gid = current_task->gid;
    current_task->gid = 0;
    task_create(SBX_APP_PROMPT, prompt_app_task, NULL, PROC_KSTACK, 2, &console_tty);
    current_task->gid = asker_gid;
    root_leave(asker);
}

/* detail: 0 for a permission, or SBX_PORT_DETAIL for a port. A port is asked about even when the permission is
 * allowed; the result is then SBX_ALLOW only after a yes to exactly this question. */
static int prompt(int app, int uid, int perm, uint32_t detail)
{
    int r, spawns = 0, port = SBX_ASK;          /* port: what the user said about this port */
    uint32_t t0 = millis(), spawned = 0, serial = 0;
    for (;;) {
        r = t_check(app, uid, perm);     /* the user may have answered the same question elsewhere */
        if ((detail ? r == SBX_DENY : r != SBX_ASK) || !can_ask(uid) || millis() - t0 > PROMPT_TIMEOUT_MS) break;
        int answer = 0, st;
        struct sbx_pq_item front;
        bool mine_shown = false;
        uint32_t now = millis();                /* read before the section: nothing but table work inside */
        irq_state_t f = arch_irq_save();
        if (!serial) {
            st = sbx_pq_ask(app, uid, perm, now, &serial);
            /* SBX_PQ_BUSY: another process or thread of this app is asking; wait for its answer */
            if (st == SBX_PQ_FULL || st == SBX_PQ_BACKOFF) { arch_irq_restore(f); break; }
            if (st == SBX_PQ_QUEUED) sbx_pq_detail(serial, detail);
            st = SBX_PQ_WAITING;
        } else {
            st = sbx_pq_poll(serial, now, &answer);
        }
        if (serial && st == SBX_PQ_WAITING) mine_shown = sbx_pq_front(now, &front) && front.serial == serial;
        arch_irq_restore(f);
        if (st == SBX_PQ_ANSWERED) {
            serial = 0;
            /* a no to a port stores nothing: it neither takes back a permission given before nor decides one
             * that was not (the firewall keeps the app quiet for a while instead) */
            if (answer > 0 || (!answer && !detail)) set_grant(app, uid, perm, answer > 0);
            if (answer >= 0) port = answer ? SBX_ALLOW : SBX_DENY;
            r = t_check(app, uid, perm); /* dismissed: refused now, asked again next time */
            break;
        }
        if (st == SBX_PQ_EXPIRED) { serial = 0; break; }        /* gave way or timed out: still not asked */
        if (mine_shown && !prompt_app_running() && (!spawns || millis() - spawned > PROMPT_SPAWN_MS)) {
            if (spawns++ == PROMPT_SPAWNS) break;       /* the prompt app does not come up: nobody can be asked */
            spawned = millis();
            f = arch_irq_save();
            sbx_pq_delivered(serial, false);            /* a new permd shows the question (again) */
            arch_irq_restore(f);
            prompt_app_start();
        }
        if (mine_shown) sem_post(&req_sem);
        task_sleep(50);
    }
    if (serial) {                               /* gave up: the prompt app closes the window (sbx_prompt_pending) */
        irq_state_t f = arch_irq_save();
        sbx_pq_cancel(serial);
        arch_irq_restore(f);
    }
    if (detail) return r == SBX_DENY ? SBX_DENY : port;
    return r;
}

/* Who is at the screen, asked of the login code outside any table section (its hooks are another module's and
 * may take their time): the user id, -1 for "whoever" when there is no login code, -2 when nobody can be asked
 * (nobody signed in, or the screen is locked). */
#define SCREEN_ANYBODY (-1)
#define SCREEN_NOBODY  (-2)
static int screen_user(void)
{
    if (!session_active()) return SCREEN_NOBODY;
    return session_uid ? session_uid() : SCREEN_ANYBODY;
}

static bool screen_is(int screen, int uid) { return screen == SCREEN_ANYBODY || (screen >= 0 && screen == uid); }

int sbx_prompt_wait(struct sbx_prompt *out, uint32_t timeout_ms)
{
    ensure();
    struct sbx_pq_item q;
    struct sbx_app_info info;
    for (int pass = 0; pass < 2; pass++) {
        int screen = screen_user();
        uint32_t now = millis();
        irq_state_t f = arch_irq_save();
        bool have = sbx_pq_front(now, &q) && !q.delivered;
        /* One section: which question, whose app and under which name are read together, and remembered */
        if (have && screen_is(screen, q.uid) && !sbx_core_info(q.app, 0, &info)) {
            sbx_pq_delivered(q.serial, true);
            shown.serial = q.serial;
            shown.app = q.app; shown.uid = q.uid; shown.perm = q.perm;
            memcpy(shown.id, info.id, sizeof(shown.id));
        } else have = false;
        arch_irq_restore(f);
        if (have) {
            memset(out, 0, sizeof(*out));
            out->serial = q.serial;
            out->perm = q.perm;
            out->detail = q.detail;
            strlcpy(out->app_name, info.name, sizeof(out->app_name));
            strlcpy(out->app_id, info.id, sizeof(out->app_id));
            return 1;
        }
        if (!pass) sem_wait_timeout(&req_sem, timeout_ms);
    }
    return 0;
}

bool sbx_prompt_pending(uint32_t serial)
{
    /* gone when the asker ended or gave way, the screen was locked, the user logged out or another user took
     * the screen */
    struct sbx_pq_item q;
    int screen = screen_user();
    uint32_t now = millis();
    irq_state_t f = arch_irq_save();
    bool front = sbx_pq_front(now, &q) && q.serial == serial;
    arch_irq_restore(f);
    return front && screen_is(screen, q.uid);
}

void sbx_prompt_answer(uint32_t serial, int allow)
{
    /* The answer counts only if it is for the question that was handed out last, that question is still the
     * one on the screen (its asker is still waiting), it is still about the same app, user and permission, and
     * that user is still the one at an unlocked screen. Anything else is dropped: nothing is recorded, and the
     * question ends as not yet asked. */
    struct sbx_pq_item q;
    int screen = screen_user();
    uint32_t now = millis();
    irq_state_t f = arch_irq_save();
    if (serial && serial == shown.serial && sbx_pq_front(now, &q) && q.serial == serial && screen_is(screen, q.uid) &&
        q.app == shown.app && q.uid == shown.uid && q.perm == shown.perm && sbx_core_is(q.app, shown.id))
        sbx_pq_answer(serial, allow);
    shown.serial = 0;                           /* one answer per question handed out */
    arch_irq_restore(f);
}

/* The facts the rule of kernel/sandbox_core.c looks at. Without the login work there is no session to compare
 * with: the switch alone decides. */
static struct sbx_screen_state screen_state(int uid)
{
    int st = session_state ? session_state() : SESSION_ACTIVE_VALUE;
    return (struct sbx_screen_state){ .remote_dev = setting_get_int(SBX_SETTING_REMOTE, 1) != 0,
                                      .signed_in = st != SESSION_NONE_VALUE,
                                      .unlocked = st == SESSION_ACTIVE_VALUE,
                                      .uid = session_uid ? session_uid() : uid };
}

static struct sbx_caller caller(int uid, int perm)
{
    int app = sbx_current();
    struct sbx_caller c = { .system = app == SBX_APP_SYSTEM, .uid = uid, .standing = SBX_DENY };
    if (!c.system) {
        c.origin = t_origin(app);
        c.standing = t_check(app, uid, perm);
    }
#ifdef INPUT_INJECT_TEST            /* the test image of tools/inject-test.py: pose as another maker's app */
    if (win_test_not_system) c = (struct sbx_caller){ .origin = APP_ORIGIN_THIRD_PARTY, .standing = SBX_ALLOW, .uid = uid };
#endif
    return c;
}

/* Remote development (the SSH server's screenshot and input commands, docs/sdk/sdk-design.md): may the remote user
 * `uid` see the screen (SBX_SCREEN) or send it input (SBX_INPUT)? Only while the switch in Privacy
 * is on, somebody is signed in and the screen is not locked, and only the user who is signed in on the screen. */
bool sbx_remote_allowed(int uid, int what)
{
    if (what != SBX_SCREEN && what != SBX_INPUT) return false;
    struct sbx_screen_state s = screen_state(uid);
    return sbx_rule_remote(uid, &s, false);
}

/* Hooks for the display server's injected input (planned there; weak defaults on its side). */
bool win_caller_is_system(void) { return sbx_current() == SBX_APP_SYSTEM; }      /* a kernel task or a system app */

/* Injecting input: the system, or an app of the vendor that holds Input Control; and always the remote rule */
bool win_inject_allowed(int caller_uid)
{
    struct sbx_caller c = caller(caller_uid, SBX_INPUT);
    struct sbx_screen_state s = screen_state(caller_uid);
    return sbx_rule_inject(&c, &s);
}

/* Taking a screenshot: the system, or an app of the vendor that holds Screen Recording; the switch must be on
 * and the caller's user must be the one signed in. Unlike input, a locked screen does not refuse: the display
 * server hands out only the lock screen's own picture then. Nobody signed in: refused. */
bool win_screenshot_allowed(int caller_uid)
{
    struct sbx_caller c = caller(caller_uid, SBX_SCREEN);
    struct sbx_screen_state s = screen_state(caller_uid);
    return sbx_rule_screenshot(&c, &s);
}

/* Capturing for an app (win_capture of include/win.h): asked on every call. Refused behind a locked screen for
 * every caller, system apps included. */
bool win_capture_allowed(int caller_uid)
{
    struct sbx_caller c = caller(caller_uid, SBX_SCREEN);
    struct sbx_screen_state s = screen_state(caller_uid);
    return sbx_rule_capture(&c, &s);
}

/* ---- check points ---- */
int sbx_check(int app, int uid, int perm) { return t_check(app, uid, perm); }

static void log_denial(int app, int perm, const char *path)
{
    if (app < 0 || app >= SBX_MAX_APPS || (logged[app] & SBX_BIT(perm))) return;
    logged[app] |= SBX_BIT(perm);
    struct sbx_app_info info;
    const struct sbx_desc *d = sbx_describe(perm);
    if (t_info(app, 0, &info) || !d) return;
    if (path) kprintf("[sandbox] %s: %s denied (%s)\n", info.id, d->key, path);
    else kprintf("[sandbox] %s: %s denied\n", info.id, d->key);
}

/* Only an app the user is looking at may put a question on the screen: a process without a window (a
 * background task, a command line tool) is refused without one, and the permission stays undecided. */
static bool has_window(void)
{
    const struct proc *p = proc_current();
    return p && proc_has_window(p);
}

static bool proc_is_helper(void)
{
    const struct proc *p = proc_current();
    return p && p->helper;
}

int sbx_ask_port(int app, int uid, uint32_t detail)
{
    ensure();
    if (app < 0) return SBX_DENY;
    int r = t_check(app, uid, SBX_NET_LISTEN);
    if (r == SBX_DENY) return SBX_DENY;
    if (proc_is_helper() || proc_is_developer(proc_current()) || !has_window()) return SBX_ASK;   /* as for every first use: only an app the user sees */
    return prompt(app, uid, SBX_NET_LISTEN, detail);
}

static bool asked_by_port(int app, int perm)
{
    return perm == SBX_NET_LISTEN && t_origin(app) < APP_ORIGIN_FIRST_PARTY;
}

static bool ask(int app, int perm, const char *path)
{
    int uid = current_task->uid;                /* grants belong to the user running the app */
    int r = t_check(app, uid, perm);
    /* a helper of an app never asks: the app's own window does, before it needs the helper (docs/packages/helpers.md) */
    /* A third party is never asked for "incoming connections" in general: its question names a port and comes
     * from the call that asks for it (sbx_ask_port). listen() and bind() alone are just refused. */
    if (r == SBX_ASK && !asked_by_port(app, perm) && !proc_is_helper() && !proc_is_developer(proc_current()) && has_window())
        r = prompt(app, uid, perm, 0);
    if (r != SBX_ALLOW) log_denial(app, perm, path);        /* once per app and permission: the log is not a flood */
    return r == SBX_ALLOW;
}

bool sbx_ask(int perm)
{
    int app = sbx_current();
    return app == SBX_APP_SYSTEM || ask(app, perm, NULL);
}

/* ---- the Developer switch (docs/security/sandbox-design.md, "Developer tools") ---- */
bool perm_developer_enabled(uint16_t uid)
{
    ensure();
    return t_developer(uid);
}

int sbx_set_developer(int uid, bool on)
{
    ensure();
    TABLE_LOCK();
    int r = sbx_core_set_developer(uid, on);
    if (!r) version++;
    TABLE_UNLOCK();
    return r ? -1 : save();
}

/* Turning it on needs an administrator's consent to "developer-on" for the user's name, given to this task */
int sbx_developer_on(void)
{
    struct user u;
    uint16_t uid = current_task->uid, me = root_enter();
    int r = user_by_uid(uid, &u);
    root_leave(me);
    if (r || !uid || !session_admin_use(SESSION_ADMIN_DEVELOPER, u.name)) return -C3_EACCES;
    return sbx_set_developer(uid, true) ? -C3_EIO : 0;
}

int sbx_link_dir(char *out, int max)
{
    const struct proc *p = proc_current();
    if (!proc_is_developer(p)) return sbx_app_dir(out, max);
    const struct sbx_proc *s = p->sandbox;
    return s && handle_of(p) >= 0 ? sbx_user_dir(s->home, SBX_DIR_DEVELOPER, NULL, out, (size_t)max) : -1;
}

/* ---- the hooks of the system call gate (include/perm.h): thin wrappers over the above ---- */
static const uint8_t class_to_perm[PERM_COUNT] = {     /* permission + 1; 0 = no user can grant it: refused */
    [PERM_NETWORK]         = SBX_NETWORK + 1,
    [PERM_CLIPBOARD]       = SBX_CLIPBOARD + 1,
    [PERM_LAUNCH]          = SBX_LAUNCH + 1,
    [PERM_SETTINGS_WRITE]  = SBX_SETTINGS + 1,
    [PERM_SYSTEM]          = 0,                         /* ending other apps, clock, users, power: system apps only */
    [PERM_SCREEN]          = SBX_SCREEN + 1,
    [PERM_INPUT]           = SBX_INPUT + 1,
    [PERM_NET_LISTEN]      = SBX_NET_LISTEN + 1,
    [PERM_DEV_INSTALL]     = SBX_DEV_INSTALL + 1,
    [PERM_AUDIO]           = SBX_MICROPHONE + 1,
    [PERM_CAMERA]          = SBX_CAMERA + 1,
    [PERM_NOTIFY]          = SBX_NOTIFY + 1,
    [PERM_KEYCHAIN_OTHERS] = SBX_KEYCHAIN_OTHERS + 1,
    [PERM_WINDOWS]         = SBX_WINDOWS + 1,
    [PERM_WINDOW_THUMBNAILS] = SBX_WINDOW_THUMBNAILS + 1,
    [PERM_GPU]             = SBX_GPU + 1,
};

/* The system and the vendor's apps may be reached from anywhere, a third party from the local network, and
 * nobody without "net-listen" at all */
int perm_listen_scope(const struct proc *p)
{
    if (p->is_system) return PERM_LISTEN_ANY;
    int app = handle_of(p);
    if (app < 0 || t_check(app, current_task->uid, SBX_NET_LISTEN) != SBX_ALLOW) return PERM_LISTEN_NONE;
    return t_origin(app) >= APP_ORIGIN_FIRST_PARTY ? PERM_LISTEN_ANY : PERM_LISTEN_LAN;
}

int perm_check(const struct proc *p, int perm)
{
    if (perm == PERM_NONE || p->is_system) return 0;
    if (p->composer) return perm == PERM_GPU ? 0 : -C3_EACCES;     /* the composer has no record: this alone */
    if (perm < 0 || perm >= PERM_COUNT || !class_to_perm[perm]) return -C3_EACCES;
    return ask(handle_of(p), class_to_perm[perm] - 1, NULL) ? 0 : -C3_EACCES;
}

/* sbx_look_fn on the file system, as the calling user */
static int look(void *ctx, const char *path, unsigned *uid, unsigned *mode)
{
    struct vstat st;
    int r = vfs_stat(path, &st);
    if (r) return r == VE_NOENT || r == VE_NOTDIR ? 1 : -1;
    *uid = st.uid;
    *mode = st.mode;
    return 0;
}

/* For a call that needs two permissions: whether this one is refused whatever the user answers about the other,
 * because the app can never hold it, the user has said no, or ask() would refuse it without a question (a third
 * party's "net-listen" that no port was allowed for yet). Logged like any other denial. */
int perm_refused(const struct proc *p, int perm)
{
    if (perm == PERM_NONE || p->is_system) return 0;
    if (perm < 0 || perm >= PERM_COUNT || !class_to_perm[perm]) return -C3_EACCES;
    int app = handle_of(p), which = class_to_perm[perm] - 1;
    int r = t_check(app, current_task->uid, which);
    if (r == SBX_ALLOW || (r == SBX_ASK && !asked_by_port(app, which))) return 0;
    log_denial(app, which, NULL);
    return -C3_EACCES;
}

/* A raw socket is given packets from anywhere, so a third party never gets one, also when it holds "net-listen"
 * for a port. Logged as a denial of that permission. */
int perm_raw_refused(const struct proc *p)
{
    if (p->is_system) return 0;
    int app = handle_of(p);
    if (app >= 0 && t_origin(app) >= APP_ORIGIN_FIRST_PARTY) return 0;
    log_denial(app, SBX_NET_LISTEN, NULL);
    return -C3_EACCES;
}

/* Is abs in the folder of an installed shared library of the vendor's, whether or not an app names it? */
static bool library_file(const char *abs_path)
{
    char id[PKG_ID_MAX];
    return pkg_is_library && sbx_package_of(abs_path, id, sizeof(id)) && pkg_is_library(id);
}

/* What the rules say about a path without asking anybody: SBX_PATH_OK, SBX_PATH_NEVER or the permission that a
 * question would be about */
static int path_need(const struct proc *p, int app, const char *abs_path, int access)
{
    const struct sbx_proc *s = p->sandbox;
    /* The composer reads its own package and uses its two devices, and nothing else: no library, no configuration
     * and no /etc/ld.so.preload from anywhere that is not the signed package */
    if (p->composer) {
        int what = compose_path(abs_path, (access & PERM_ACC_WRITE) != 0);
        return what == COMPOSE_PATH_DEVICE || (what == COMPOSE_PATH_PACKAGE && sbx_system_trusted(abs_path, look, NULL))
               ? SBX_PATH_OK : SBX_PATH_NEVER;
    }
    /* A marked process has rules of its own, while its user's switch is on */
    if (proc_is_developer(p))
        return app >= 0 && s ?
               sbx_core_dev_path(abs_path, current_task->uid, s->home, (access & PERM_ACC_WRITE) != 0, look, NULL) : SBX_PATH_NEVER;
    /* Libraries are open to every app for reading: the system's and the optional codecs here, installed shared
     * libraries below. What is not root's there (a user's file, one that others may write) falls under the rules
     * below like any other path. */
    if (app != SBX_APP_NONE && !(access & PERM_ACC_WRITE) && sbx_system_path(abs_path) &&
        sbx_system_trusted(abs_path, look, NULL)) return SBX_PATH_OK;
    /* The Vulkan loader's list of drivers, for an app that may use the GPU: read, never written */
    if (app != SBX_APP_NONE && !(access & PERM_ACC_WRITE) && t_gpu_file(app, current_task->uid, abs_path) &&
        sbx_system_trusted(abs_path, look, NULL)) return SBX_PATH_OK;
    /* The DNS servers, for an app that may use the network: read, never written */
    if (app != SBX_APP_NONE && !(access & PERM_ACC_WRITE) && t_net_file(app, current_task->uid, abs_path) &&
        sbx_system_trusted(abs_path, look, NULL)) return SBX_PATH_OK;
    /* The folders of the app's shared libraries: read, never written */
    if (app != SBX_APP_NONE && !(access & PERM_ACC_WRITE) && perm_dependency_file(p, abs_path)) return SBX_PATH_OK;
    /* A shared library the app does not name. Asked after its own ones, which cost no read of the disk */
    if (app != SBX_APP_NONE && !(access & PERM_ACC_WRITE) && library_file(abs_path) &&
        sbx_system_trusted(abs_path, look, NULL)) return SBX_PATH_OK;
    return t_path(app, current_task->uid, abs_path, s ? s->home : "", (access & PERM_ACC_WRITE) != 0);
}

bool perm_path_granted(const struct proc *p, const char *abs_path, int access)
{
    return p->is_system || path_need(p, handle_of(p), abs_path, access) == SBX_PATH_OK;
}

bool perm_path_ancestor(const struct proc *p, const char *abs_path)
{
    const struct sbx_proc *s = p->sandbox;
    int app = handle_of(p);
    if (app < 0 || !s) return false;
    if (proc_is_developer(p)) return sbx_core_dev_ancestor(abs_path, s->home);
    TABLE_LOCK();
    bool r = sbx_core_ancestor(app, abs_path, s->home);
    TABLE_UNLOCK();
    return r;
}

bool perm_app_path_granted(int ref, const char *app, int uid, const char *abs_path, int access)
{
    char home[48];                                      /* as struct sbx_proc keeps it */
    return ref >= 0 && t_is(ref, app) && !home_of_uid((uint16_t)uid, home, sizeof(home)) &&
           t_path(ref, uid, abs_path, home, (access & PERM_ACC_WRITE) != 0) == SBX_PATH_OK;
}

bool perm_drop_closed(const struct proc *p, const char *abs_path)
{
    const struct sbx_proc *s = p->sandbox;
    return !s || sbx_core_drop_closed(p->app_id, abs_path, s->home);
}

int perm_check_path(const struct proc *p, const char *abs_path, int access)
{
    if (p->is_system) return 0;
    int app = handle_of(p);
    int need = path_need(p, app, abs_path, access);
    if (need == SBX_PATH_OK) return 0;
    if (need == SBX_PATH_NEVER) return -C3_EACCES;
    return ask(app, need, abs_path) ? 0 : -C3_EACCES;
}

/* A sandboxed app with the "Open other apps" permission starts a program by its name and nothing else: a
 * system app or an installed app, which then runs as itself with its own rights. No arguments at all: the
 * started program may be a system app without restrictions, and an argument (a path) would make it act where
 * the caller may not (a confused deputy). No path, built-in command, package or shell syntax either. */
int perm_check_launch(const struct proc *p, const char *line)
{
    if (p->is_system) return 0;
    char word[32];
    PATH_BUF(path);
    if (!path) return -C3_EACCES;
    if (!sbx_launch_name(line, word, sizeof(word))) return -C3_EACCES;
    /* For a name without a '/' proc_resolve() knows two places only: the system image and /data/apps/<id>/app.elf.
     * There is no search path and no current folder, so a loose program file is never found. */
    return shell_find_cmd(word) || !proc_resolve(word, path, VPATH_MAX) ? -C3_EACCES : 0;
}

/* A setting by name, for reading or writing (the write also needs the class PERM_SETTINGS_WRITE, checked by
 * the gate). A sandboxed app reaches only the keys of sbx_setting_key_ok(). */
int perm_check_setting(const struct proc *p, const char *key, bool write)
{
    if (p->is_system) return 0;
    return sbx_setting_key_ok(key) ? 0 : -C3_EACCES;
}

/* The table work of a process start: the slot of its app, or a negative SBX_E_* code. Table section only. */
static int start_locked(const char *id, const char *name, const struct sbx_manifest *m, bool vendor, bool jit)
{
    int h = sbx_core_find(id);
    struct sbx_app_info info;
    if (h >= 0 && !sbx_core_info(h, 0, &info) && info.installed) {
        if (info.system) return SBX_E_ID;               /* never: the loader gives system ids to system apps only */
        /* the origin is decided before its first check and restricted grants follow it; a newer version may
         * ask for less */
        if (sbx_core_jit(h, jit) == SBX_E_AGAIN || sbx_core_trust(h, vendor) == SBX_E_AGAIN ||
            sbx_core_refresh(h, m) == SBX_E_AGAIN) return SBX_E_AGAIN;
    } else {
        h = sbx_core_register(id, name, NULL, m, false);
        if (h >= 0 && (sbx_core_jit(h, jit) == SBX_E_AGAIN || sbx_core_trust(h, vendor) == SBX_E_AGAIN))
            return SBX_E_AGAIN;
    }
    version++;
    return h;
}

/* A helper joins the record of its app and changes nothing in it: the manifest is the app's (app.elf), so one inside
 * a helper neither adds a permission nor takes a grant away, and a new helper does not count as a fresh start of the
 * app for unanswered questions. No record of an installed app: no slot, everything is denied. */
static void helper_start(struct proc *p)
{
    struct sbx_app_info info;
    int h = t_find(p->app_id);
    if (h < 0 || t_info(h, current_task->uid, &info) || !info.installed || info.system) return;
    struct sbx_proc *s = kmalloc_owner(sizeof(*s), OWNER_KERNEL);
    if (!s) return;
    s->app = h;
    s->uid = current_task->uid;
    s->deps_known = false;
    home_of_uid(current_task->uid, s->home, sizeof(s->home));
    p->sandbox = s;
}

void perm_proc_start(struct proc *p)
{
    ensure();
    p->sandbox = NULL;
    /* One identity for every program of the developer's tools, whatever file it is, so that a build does not fill
     * the app table. Only the network is in its manifest: everything else is refused without a question. */
    if (proc_is_developer(p)) strlcpy(p->app_id, SBX_DEV_ID, sizeof(p->app_id));
    /* a codec reader whose is_system was cleared has no record: every permission is refused (handle_of()) */
    if (p->is_system || perm_codec_reader(p)) return;
    if (p->composer) return;                            /* no record: perm_check() and path_need() answer for it */
    if (p->helper) { helper_start(p); return; }
    struct sbx_manifest m;
    bool have = p->manifest && !sbx_manifest_parse(p->manifest, p->manifest_len, &m);
    if (p->manifest && !have) kprintf("[sandbox] %s: bad manifest, it may ask for nothing\n", p->app_id);
    struct sbx_proc *s = kmalloc_owner(sizeof(*s), OWNER_KERNEL);
    if (!s) return;                                     /* no slot: everything is denied */
    char name[32] = "";
    bool vendor = false, jit = false;
    if (proc_is_developer(p)) {
        m = (struct sbx_manifest){ SBX_MANIFEST_VERSION, sizeof(m), SBX_BIT(SBX_NETWORK) | SBX_BIT(SBX_NET_LISTEN), 0, 0 };
        have = true;
        strlcpy(name, "Developer tools", sizeof(name));
    } else if (installed_exe(p)) {                             /* file I/O before the lock */
        installed_name(p->app_id, name, sizeof(name));
        vendor = vendor_signed(p->app_id);
        jit = jit_declared(p->app_id);
        /* what a package may ask for is what its app.elf declares: the note of another of its programs (a
         * background task) must not widen that, nor, by saying nothing, take grants away */
        PATH_BUF(path);                                 /* the whole path: a task may be another "app.elf" */
        if (path) ksnprintf(path, VPATH_MAX, "%s/%s/app.elf", SBX_APP_ROOT, p->app_id);
        if (!path) have = false;                        /* without memory it may ask for nothing */
        else if (strcmp(p->exe, path)) have = !file_manifest(path, &m);
    }
    int h;
    MUTATE(h, start_locked(p->app_id, name, have ? &m : NULL, vendor, jit));
    if (h < 0) {
        kprintf("[sandbox] %s: no room in the app table, everything is denied\n", p->app_id);
        kfree(s);
        return;
    }
    irq_state_t f = arch_irq_save();
    sbx_pq_new_process(h, current_task->uid);           /* a fresh process may ask again after unanswered questions */
    arch_irq_restore(f);
    s->app = h;
    s->uid = current_task->uid;
    s->deps_known = false;
    home_of_uid(current_task->uid, s->home, sizeof(s->home));
    p->sandbox = s;
    PATH_BUF(dir);
    /* an installed app finds its data folder ready; a loose program gets one when it asks (sbx_app_dir) */
    if (dir && installed_exe(p) && sbx_user_dir(s->home, SBX_DIR_OWN, p->app_id, dir, VPATH_MAX) > 0) make_own_dir(dir);
}

/* The libraries of the process's app: their number, ids into ids[SBX_DEPS_MAX]. Asked of the installer once
 * per process and again after something was installed or removed. May sleep: no lock is held around the call. */
static int dependencies(const struct proc *p, char ids[][PKG_ID_MAX])
{
    struct sbx_proc *s = p->sandbox;
    if (!s || !pkg_dependencies) return 0;
    uint32_t gen = pkg_generation ? pkg_generation() : 0;
    int n = -1;
    {
        TABLE_LOCK();
        if (s->deps_known && s->deps_gen == gen) {
            n = s->ndeps;
            memcpy(ids, s->deps, sizeof(s->deps));
        }
        TABLE_UNLOCK();
    }
    if (n >= 0) return n;
    n = pkg_dependencies(p->app_id, ids, SBX_DEPS_MAX);
    if (n < 0) return 0;                                    /* cannot tell now: nothing, and ask again */
    if (n > SBX_DEPS_MAX) n = SBX_DEPS_MAX;
    TABLE_LOCK();
    memcpy(s->deps, ids, (size_t)n * sizeof(s->deps[0]));
    s->ndeps = (uint8_t)n;
    s->deps_gen = gen;
    s->deps_known = true;
    TABLE_UNLOCK();
    return n;
}

bool perm_link_closed(const struct proc *p, const char *link)
{
    const struct sbx_proc *s = p->sandbox;
    /* a codec reader follows the links of its folder (libraries are named through them). No file system call
     * here: the walk that asks holds the file system, and what the link leads to is judged by the path rule */
    if (perm_codec_reader(p) && sbx_codec_path(p->exe, link)) return false;
    return !p->is_system && sbx_core_closed(p->app_id, link, s ? s->home : "");
}

/* A program that is in the image is always loaded from there (or from a signed update of it), never from a file
 * of the disk at the same path, so exe says what runs */
bool perm_codec_reader(const struct proc *p)
{
    return sbx_codec_folder(p->exe) && sysimg_find(p->exe + sizeof("/system/apps/") - 1);
}

bool perm_codec_file(const struct proc *p, const char *abs_path)
{
    return perm_codec_reader(p) && sbx_codec_path(p->exe, abs_path) && sbx_system_trusted(abs_path, look, NULL);
}

bool perm_loader_allowed(const struct proc *p, const char *abs_path)
{
    /* code from outside the system runs only in a process that can reach nothing */
    if ((p->deny & C3_SPAWN_MASK) != C3_SPAWN_MASK) return false;
    return perm_codec_file(p, abs_path) && strcmp(abs_path, sbx_codec_folder(p->exe));
}

bool perm_dependency_file(const struct proc *p, const char *abs_path)
{
    /* the prefix first: no other path costs a question to the installer */
    if (p->is_system || strncmp(abs_path, SBX_APP_ROOT "/", sizeof(SBX_APP_ROOT))) return false;
    char ids[SBX_DEPS_MAX][PKG_ID_MAX];
    for (int i = 0, n = dependencies(p, ids); i < n; i++)
        if (sbx_package_path(abs_path, ids[i])) return true;
    return false;
}

bool perm_helper_allowed(const struct proc *caller, const char *path)
{
    if (caller->is_system) return false;                    /* a helper runs as its app: only the app starts it */
    if (sbx_package_helper(path, caller->app_id)) return true;
    char ids[SBX_DEPS_MAX][PKG_ID_MAX];
    for (int i = 0, n = dependencies(caller, ids); i < n; i++)
        if (sbx_package_helper(path, ids[i])) return true;
    return false;
}

int perm_windows_ref(const struct proc *p) { return handle_of(p); }

bool perm_windows_allowed(int ref, const char *app, int uid)
{
    if (ref == SBX_APP_SYSTEM) return true;
    TABLE_LOCK();                   /* the slot may belong to another app by now */
    bool ok = t_is(ref, app) && t_check(ref, uid, SBX_WINDOWS) == SBX_ALLOW;
    TABLE_UNLOCK();
    return ok;
}

/* May this process run code it creates (include/perm.h)? All of these must hold: a sandboxed, unrestricted
 * process of an installed app; its package declares exactly the program that was loaded; and the user's standing
 * is "allow". An undecided permission is a no and raises no prompt: the app asks with sbx_request(). Nothing is
 * inherited: every program start is asked about on its own path. */
bool perm_jit_allowed(const struct proc *p)
{
    const struct sbx_proc *s = p->sandbox;
    if (p->is_system || p->restrict_level || !s) return false;
    /* the table says no unless the installed package declares the permission */
    if (t_check(handle_of(p), s->uid, SBX_JIT) != SBX_ALLOW) return false;
    char *text = kmalloc(SBX_JIT_BYTES + 1), *theirs = kmalloc(SBX_JIT_BYTES + 1);
    bool r = false;
    if (text && theirs) {
        char ids[SBX_DEPS_MAX][PKG_ID_MAX];
        int ndeps = dependencies(p, ids);
        uint16_t me = root_enter();
        size_t n = jit_file(p->app_id, text);
        r = sbx_jit_listed(text, n, p->app_id, p->exe);
        for (int i = 0; i < ndeps && !r; i++)               /* a helper of a library, run as this app */
            if (sbx_package_helper(p->exe, ids[i]))
                r = sbx_jit_listed_dep(text, n, theirs, jit_file(ids[i], theirs), ids[i], p->exe);
        root_leave(me);
    }
    kfree(text);
    kfree(theirs);
    return r;
}

/* May run in another task than the process's own (the reaper). */
void perm_proc_exit(struct proc *p)
{
    struct sbx_proc *s = p->sandbox;
    if (!s) return;
    p->sandbox = NULL;
    if (!installed_exe(p)) {
        /* A loose program is known only while it runs: with decisions it stays as a record that makes room
         * when the table is full, without decisions it is forgotten. */
        /* The task table is read in the same section: a process that ends on another core clears its task's
         * proc pointer under the kernel lock before it frees the record (the process layer's rule), so a pointer
         * read here stays valid until the section ends. */
        bool running = false;
        TABLE_LOCK();
        for (int i = 1; i < MAX_TASKS && !running; i++) {
            const struct proc *q = tasks[i].proc;
            running = q && q != p && tasks[i].state != T_FREE && tasks[i].state != T_ZOMBIE && tasks[i].state != T_ENDED && !strcmp(q->app_id, p->app_id);
        }
        if (!running && t_is(s->app, p->app_id)) { sbx_core_retire(s->app); version++; }
        TABLE_UNLOCK();
    }
    kfree(s);
}

/* ---- for System Settings, the keychain app, the loader and the installer ---- */
uint32_t sbx_version(void) { return version; }

int sbx_app_count(void) { ensure(); return t_count(); }

int sbx_app_room(void)
{
    ensure();
    TABLE_LOCK();
    int n = sbx_core_room();
    TABLE_UNLOCK();
    return n;
}

int sbx_app_info(int index, int uid, struct sbx_app_info *out)
{
    ensure();
    if (index < 0 || index >= t_count()) return -1;
    if (t_info(index, uid, out)) memset(out, 0, sizeof(*out));   /* an empty slot: id[0] == 0 */
    return 0;
}

int sbx_find(const char *app_id) { ensure(); return t_find(app_id); }
bool sbx_multi_instance(const char *app_id)
{
    ensure();
    TABLE_LOCK();
    bool r = sbx_core_multi_instance(sbx_core_find(app_id));
    TABLE_UNLOCK();
    return r;
}

int sbx_query(const char *app_id, int uid, int perm)
{
    ensure();
    int h = t_find(app_id);
    return h < 0 ? SBX_DENY : t_check(h, uid, perm);
}

int sbx_request_for(const char *app_id, int uid, int perm)
{
    ensure();
    int h = t_find(app_id);
    if (h < 0) return SBX_DENY;
    int r = t_check(h, uid, perm);
    if (r == SBX_ASK) r = prompt(h, uid, perm, 0);
    return r == SBX_ASK ? SBX_DENY : r;     /* nobody could be asked: refused for now */
}

int sbx_set(int app, int uid, int perm, bool allow)
{
    ensure();
    return set_grant(app, uid, perm, allow);
}

static int unset_locked(int app, int uid, int perm)
{
    int r = sbx_core_unset(app, uid, perm);
    if (!r) version++;
    return r;
}

int sbx_unset(int app, int uid, int perm)
{
    ensure();
    int r;
    MUTATE(r, unset_locked(app, uid, perm));
    if (r) return r;
    if (app >= 0 && app < SBX_MAX_APPS) logged[app] &= ~SBX_BIT(perm);
    save();
    return 0;
}

void sbx_reset_user(int uid)
{
    ensure();
    int r;
    MUTATE(r, sbx_core_clear_user(uid));        /* in batches when the user has many grants */
    version++;
    memset(logged, 0, sizeof(logged));
    save();
}

static int clear_locked(int app, int uid)
{
    int r = sbx_core_clear(app, uid);
    if (!r) version++;
    return r;
}

int sbx_reset(int app, int uid)
{
    ensure();
    int r;
    MUTATE(r, clear_locked(app, uid));
    if (r) return r;
    if (app >= 0 && app < SBX_MAX_APPS) logged[app] = 0;
    save();
    return 0;
}

static int register_locked(const char *id, const char *name, const char *cmd, const struct sbx_manifest *m, bool from_system_image)
{
    int h = sbx_core_find(id);
    struct sbx_app_info info;
    if (h >= 0 && !sbx_core_info(h, 0, &info) && info.installed && !info.system && !from_system_image) {
        if (sbx_core_refresh(h, m) == SBX_E_AGAIN) return SBX_E_AGAIN;      /* an update of an installed app */
    } else h = sbx_core_register(id, name, cmd, m, from_system_image);
    if (h >= 0) version++;
    return h;
}

int sbx_register(const char *id, const char *name, const char *cmd, const void *notes, size_t notes_len, bool from_system_image)
{
    ensure();
    struct sbx_manifest m;
    int r = sbx_note_find(notes, notes_len, &m), h;
    if (r && r != SBX_E_NONE) kprintf("[sandbox] %s: bad manifest (error %d), it may ask for nothing\n", id, r);
    MUTATE(h, register_locked(id, name, cmd, r ? NULL : &m, from_system_image));
    return h;
}

/* The installer installed or upgraded /data/apps/<id>/app.elf: read its manifest and display name here, so the
 * installer never parses the program itself. An upgrade keeps the grants, except those for permissions the new
 * manifest no longer declares. */
void pkg_installed(const char *id)
{
    ensure();
    if (!sbx_id_ok(id) || sysimg_find(id)) return;
    struct installed in;
    uint16_t me = root_enter();
    if (installed_library(id)) { root_leave(me); return; }
    read_installed(id, &in);                            /* the files first, then the table under the lock */
    root_leave(me);
    int h = register_as(id, &in);
    if (h < 0) { kprintf("[sandbox] %s: cannot register the app (error %d)\n", id, h); return; }
    save();                                             /* an upgrade may have dropped grants */
}

int pkg_install_check(const char *staged_elf_path, bool vendor, uint32_t *request)
{
    struct sbx_manifest m;
    *request = 0;
    uint16_t me = root_enter();
    int r = file_manifest(staged_elf_path, &m);
    root_leave(me);
    if (r == SBX_E_NONE) return 0;                      /* read fine, no manifest: it declares nothing */
    if (r == SBX_E_FILE) return -C3_EIO;                /* cannot be read, cut short or not a program: never "nothing" */
    if (r) return -C3_EINVAL;                           /* a malformed manifest */
    *request = m.request & ~SBX_BIT(SBX_JIT);           /* a note cannot ask for it: SBX_JIT_FILE does */
    /* refused here so the user learns it at install time; the check at run time does not depend on this */
    return !vendor && (m.request & SBX_RESTRICTED) ? -C3_EACCES : 0;
}

/* Forget a sandboxed app or a record of that id: 0, -1 if there is none (or it is a system app), SBX_E_AGAIN */
static int forget_locked(const char *id)
{
    int h = sbx_core_find(id);
    if (h < 0 || !sbx_core_sandboxed(h)) return -1;
    int r = sbx_core_forget(id);
    if (!r) { version++; logged[h] = 0; }
    return r;
}

/* 0 when the app's grants are gone from memory and the file on disk says the same (also when there was nothing
 * to remove and the file is in step); a negative VE_* code if the file could not be written. The grants are
 * gone from memory either way. The installer may call again (pkg_boot, for an interrupted removal): a call
 * after a failed save tries the save again. */
int pkg_removed(const char *id)
{
    ensure();
    int r;
    MUTATE(r, forget_locked(id));           /* the grants of every user; the subscribers are told */
    /* a copy that is still running is denied everything from now on (handle_of) */
    return r ? flush() : save();
}

/* ---- purge: the data folder of an app, for every user ---- */
#define PURGE_DEPTH 12

/* Remove a folder and what is in it. Only ever descends: names come from the directory itself, never "..",
 * and a symbolic link is removed as a name, never entered (vfs_stat does not follow), so nothing leads out. */
static int remove_tree(char *path, size_t max, int depth)
{
    struct vstat st;
    if (vfs_stat(path, &st)) return 0;                  /* nothing there */
    if (st.type != VT_DIR) return vfs_remove(path);
    if (depth > PURGE_DEPTH) return VE_INVAL;
    size_t n = strlen(path);
    for (;;) {
        struct vdirent de;
        int found = 0, d = vfs_opendir(path);
        if (d < 0) return d;
        while (vfs_readdir(d, &de) == 1)
            if (strcmp(de.name, ".") && strcmp(de.name, "..") && !strchr(de.name, '/')) { found = 1; break; }
        vfs_close(d);
        if (!found) break;
        if (n + 1 + strlen(de.name) + 1 > max) return VE_NAMETOOLONG;
        path[n] = '/';
        strcpy(path + n + 1, de.name);
        int r = remove_tree(path, max, depth + 1);
        path[n] = 0;
        if (r) return r;
    }
    return vfs_remove(path);
}

static int purge_home(const char *home, void *arg)
{
    PATH_BUF(path);
    if (!path) return VE_NOMEM;
    const char *id = arg;
    int n = sbx_user_dir(home, SBX_DIR_OWN, id, path, VPATH_MAX);
    if (n < 0) return 0;                                /* an account without a home */
    int r = remove_tree(path, VPATH_MAX, 0);
    /* and what sbx_appdata_retire() set aside for this id: .retired-<id>-<digits>, found by name in .appdata */
    char *slash = strrchr(path, '/');
    *slash = 0;
    for (;;) {
        struct vdirent de;
        bool found = false;
        int d = vfs_opendir(path);
        if (d < 0) break;
        while (vfs_readdir(d, &de) == 1)
            if (de.type == VT_DIR && sbx_retired_name(de.name, id)) { found = true; break; }
        vfs_close(d);
        size_t len = strlen(path);
        if (!found || len + 1 + strlen(de.name) + 1 > VPATH_MAX) break;
        path[len] = '/';
        strcpy(path + len + 1, de.name);
        int e = remove_tree(path, VPATH_MAX, 0);
        path[len] = 0;
        if (e) { if (!r) r = e; break; }                /* it is still there: do not look at it for ever */
    }
    return r;
}

/* ---- retire: an id changed hands ---- */
#define RETIRE_TRIES 1000

struct retire { const char *id; int err; };

static int retire_home(const char *home, void *arg)
{
    struct retire *rt = arg;
    PATH_BUF(from);
    PATH_BUF(to);
    struct vstat st;
    if (!from || !to) { if (!rt->err) rt->err = VE_NOMEM; return 0; }
    if (sbx_user_dir(home, SBX_DIR_OWN, rt->id, from, VPATH_MAX) < 0 || vfs_stat(from, &st)) return 0;   /* nothing there */
    int r = VE_EXIST;
    for (unsigned n = 1; n <= RETIRE_TRIES; n++) {
        if (sbx_retired_dir(home, rt->id, n, to, VPATH_MAX) < 0) { r = VE_NAMETOOLONG; break; }
        if (!vfs_stat(to, &st)) continue;               /* taken by an earlier retirement */
        r = vfs_rename(from, to);
        break;
    }
    if (r && !rt->err) rt->err = r;
    return 0;                                           /* go on with the other users whatever happened here */
}

int sbx_appdata_retire(const char *id)
{
    if (!sbx_id_ok(id)) return VE_INVAL;                /* only a folder name, never a path */
    ensure();
    struct retire rt = { id, 0 };
    uint16_t me = root_enter();
    each_home(retire_home, &rt);
    root_leave(me);
    /* The grants of the old owner, for every user. A sandboxed app or a record of that id is forgotten; if the
     * id is a system app by now there is nothing in memory, and writing the store drops the old record. */
    int r;
    MUTATE(r, forget_locked(id));
    (void)r;                                            /* nothing to forget is fine */
    int saved = save();
    return rt.err ? rt.err : saved;
}

int sbx_appdata_purge(const char *id)
{
    if (!sbx_id_ok(id)) return VE_INVAL;                /* only a folder name, never a path */
    uint16_t me = root_enter();
    int r = each_home(purge_home, (void *)(uintptr_t)id);
    root_leave(me);
    return r;
}

/* ---- shell ---- */
static void print_mask(uint32_t request, uint32_t granted, uint32_t decided)
{
    bool any = false;
    for (int p = 0; p < SBX_COUNT; p++) {
        if (!((request | decided) & SBX_BIT(p))) continue;
        printf("%s%s=%s", any ? " " : "", sbx_describe(p)->key,
               (granted & SBX_BIT(p)) ? "allow" : (decided & SBX_BIT(p)) ? "deny" : "ask");
        any = true;
    }
    if (!any) printf("(asks for nothing)");
}

/* A stand-in for the installer, for tests and demos: copy a program of the system image to
 * /data/apps/<id>/app.elf, where it is an installed (sandboxed) app like any other. */
static int install_copy(const char *sysapp, const char *id, const char *name)
{
    const struct sysapp *sa = sysimg_find(sysapp);
    char info[96];
    PATH_BUF(path);
    if (!path) return -1;
    if (!sa || !sbx_id_ok(id) || sysimg_find(id)) return -1;
    vfs_mkdir("/data");
    vfs_mkdir(SBX_APP_ROOT);
    ksnprintf(path, VPATH_MAX, "%s/%s", SBX_APP_ROOT, id);
    vfs_mkdir(path);
    ksnprintf(path, VPATH_MAX, "%s/%s/app.elf", SBX_APP_ROOT, id);
    int fd = vfs_open(path, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) return -1;
    int r = 0;
    uint8_t *page = kmalloc(4096);
    uint64_t size = (uint64_t)(sa->end - sa->start);
    if (!page) r = -1;
    for (uint64_t at = 0; !r && at < size; at += 4096) {
        uint32_t n = size - at > 4096 ? 4096 : (uint32_t)(size - at);
        if (sysimg_read(sa, at, page, n) || vfs_write(fd, page, n) != (int)n) r = -1;
    }
    kfree(page);
    if (vfs_close(fd) < 0) r = -1;
    ksnprintf(path, VPATH_MAX, "%s/%s/pkg.info", SBX_APP_ROOT, id);
    int len = ksnprintf(info, sizeof(info), "id=%s\nname=%s\n", id, name);
    if (!r && file_write(path, info, len) != len) r = -1;
    if (!r && vfs_sync()) r = -1;
    if (r) return r;
    pkg_installed(id);
    return t_find(id) < 0 ? -1 : 0;
}

/* Grants are changed by the person at the machine: in System Settings, or by root on the local console. A
 * remote session (SSH), root included, may look but not change. The session is the task at the top of the
 * caller's parent chain (the shell that reads the terminal); it is local if its terminal is the console. */
static bool on_console(void)
{
    const struct task *t = current_task;
    for (int n = 0; t->parent && n < MAX_TASKS; n++) t = &tasks[t->parent];
    return t->tty == &console_tty;
}

/* The user a command is about: the named one, or the caller */
static int user_arg(const char *name)
{
    struct user u;
    if (!name) return current_task->uid;
    if (user_by_name(name, &u)) { printf("sandbox: no user %s\n", name); return -1; }
    return u.uid;
}

/* "sandbox developer [on|off]": the caller's own switch */
static int developer_command(const char *arg)
{
    int uid = current_task->uid;
    struct user u;
    if (!arg) { printf("Developer: %s\n", perm_developer_enabled((uint16_t)uid) ? "on" : "off"); return 0; }
    if (!uid || user_by_uid((uint16_t)uid, &u)) { printf("sandbox: root has no Developer switch\n"); return 1; }
    if (!on_console()) { printf("sandbox: only on the local console or in System Settings\n"); return 1; }
    if (!strcmp(arg, "off")) return sbx_set_developer(uid, false) != 0;
    if (strcmp(arg, "on")) { printf("sandbox: developer [on|off]\n"); return 1; }
    if (!shell_ask_admin(current_task->tty, SESSION_ADMIN_DEVELOPER, u.name)) return 1;
    int r = sbx_developer_on();
    if (r) printf("sandbox: cannot turn Developer on\n");
    return r != 0;
}

APP(sandbox, "developer [on|off] | list [user] | allow|deny|ask <app> <permission> [user] | reset <app> [user] |\n"
             "               reset-all <user> | forget <id> | purge <id> | install <system app> <id> [name]",
     "app permissions (grants are per user)")
{
    ensure();
    struct sbx_app_info info;
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "list")) {
        int uid = user_arg(argc == 3 ? argv[2] : NULL);
        if (uid < 0 || (uid != current_task->uid && current_task->uid)) return 1;
        for (int i = 0; i < t_count(); i++) {
            if (t_info(i, uid, &info)) continue;
            printf("%-20s %-18s ", info.id, info.name);
            if (info.system) printf("system app: always allowed");
            else print_mask(info.request, info.granted, info.decided);
            printf("%s\n", info.installed ? "" : "  (not installed)");
        }
        return 0;
    }
    if (argc >= 2 && argc <= 3 && !strcmp(argv[1], "developer")) return developer_command(argc == 3 ? argv[2] : NULL);
    if (argc < 3) return USAGE;
    if (current_task->uid) { printf("sandbox: Permission denied\n"); return 1; }
    if (!on_console()) { printf("sandbox: only on the local console or in System Settings\n"); return 1; }
    if (!strcmp(argv[1], "install") && argc >= 4) {
        char name[32] = "";
        for (int i = 4, n = 0; i < argc && n < (int)sizeof(name) - 1; i++)
            n += ksnprintf(name + n, sizeof(name) - (size_t)n, "%s%s", i > 4 ? " " : "", argv[i]);
        if (t_find(argv[3]) < 0 && !sbx_app_room()) { printf("sandbox: %s\n", pkg_strerror(PKG_E_APP_TABLE)); return 1; }
        if (install_copy(argv[2], argv[3], name[0] ? name : argv[3])) { printf("sandbox: cannot install %s as %s\n", argv[2], argv[3]); return 1; }
        return 0;
    }
    if (!strcmp(argv[1], "purge") && argc == 3) {
        int r = sbx_appdata_purge(argv[2]);
        if (r) printf("sandbox: purge %s: %s\n", argv[2], vfs_strerror(r));
        return r != 0;
    }
    if (!strcmp(argv[1], "forget") && argc == 3) {
        int r = pkg_removed(argv[2]);
        if (r) printf("sandbox: forget %s: %s\n", argv[2], vfs_strerror(r));
        return r != 0;
    }
    if (!strcmp(argv[1], "reset-all") && argc == 3) {
        int uid = user_arg(argv[2]);
        if (uid >= 0) sbx_reset_user(uid);
        return uid < 0;
    }
    int h = t_find(argv[2]);
    if (h < 0) { printf("sandbox: no app %s\n", argv[2]); return 1; }
    if ((argc == 4 || argc == 5) && (!strcmp(argv[1], "allow") || !strcmp(argv[1], "deny") || !strcmp(argv[1], "ask"))) {
        int p = sbx_by_key(argv[3]), uid = user_arg(argc == 5 ? argv[4] : NULL);
        if (uid < 0) return 1;
        if (p >= 0 && !strcmp(argv[1], "ask")) return sbx_unset(h, uid, p) < 0;     /* forget that one answer */
        if (p < 0 || sbx_set(h, uid, p, argv[1][0] == 'a') < 0) {
            printf("sandbox: %s does not ask for %s\n", argv[2], argv[3]);
            return 1;
        }
        return 0;
    }
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "reset")) {
        int uid = user_arg(argc == 4 ? argv[3] : NULL);
        return uid < 0 || sbx_reset(h, uid) < 0;
    }
    return USAGE;
}
