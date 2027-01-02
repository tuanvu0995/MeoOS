/* init (PID 1): the service manager. It loads the service definitions, starts the services in the order
 * their "after" lists ask for, and starts a service again when it ends, with a growing delay.
 *
 * Definitions come from the built-in table (kernel/svc_file.c), SERVICE() apps in the image, the files in
 * /etc/services.d, lines of /etc/inittab that root added, and the background tasks that installed packages
 * declare (pkg_tasks). docs/system/services.md describes the format and the
 * "service" command; docs/system/services-design.md the design and what later stages add.
 *
 * Rules for this file:
 *  - The init task is the only writer of svc_table. Every other task goes through svc_request().
 *  - init never polls. It sleeps until init_wake() (a task was reclaimed, a request arrived, a connection
 *    for a service that waits, the clock was set) or until the next restart, timer or cron minute.
 *  - A service is a program, run as a user process (kernel/svc_proc.c), or a command of the kernel, run as
 *    a kernel task whose exit code is not known: an end of it that nobody asked for counts as a failure. */
#include "kernel.h"
#include "kmod.h"
#include "vinput.h"
#include "driver.h"
#include "gpu.h"
#include "driver_notice.h"
#include "cacerts.h"
#include "vfs.h"
#include "pathbuf.h"
#include "shell.h"
#include "users.h"
#include "net.h"
#include "firewall.h"
#include "fw_core.h"
#include "pkg.h"
#include "splash.h"
#include "service.h"
#include "alarm.h"
#include "session.h"
#include "clock.h"
#include "sshd_auth.h"
#include "sandbox.h"
#include "svc.h"
#ifdef CONFIG_AUDIO
#include "audio.h"
#endif

struct service svc_table[SVC_MAX];
int svc_count;

static sem_t wake;                      /* posted by init_wake() */
static uint8_t order[SVC_MAX];          /* table indexes in start order */
static int norder;

/* The one request slot. A task takes it by writing its id into 'owner' and gives it back by clearing it;
 * init runs 'fn' and answers through 'done'. init frees the slot itself if the owner died while holding it.
 * The slot is also the lock on whatever fixed buffers a request uses (the service fields below, the staging
 * area of kernel/alarm.c): only its owner and init touch them. */
static struct {
    volatile int owner;
    uint32_t owner_serial;
    int (*volatile fn)(void);           /* not NULL: a request waits for init */
    int result;
    int op, err;                        /* service requests */
    char name[SVC_FULL_NAME_MAX];
    sem_t done;
} req;

/* The session the login told of (svc_session_start, below): its user's jobs ("user = session") are armed */
static int seat_uid = -1;            /* nobody is signed in */
static int seat_next;                /* written by the owner of the request slot */

/* For the update health check (kernel/update.c): is init there and not stuck, and did it start this task? */
static int init_id = -1;            /* the task that runs init_task(), set by init_task() itself */
static uint32_t init_serial;
static volatile uint32_t busy_since;        /* ticks when the pass in progress began */
static volatile bool in_pass, init_looping; /* a pass is running; the loop has been reached */
#define INIT_PASS_MAX_MS 2000       /* a pass is short: after this long in one, init is stuck */

void init_wake(void) { sem_post(&wake); }

struct service *svc_find(const char *name)
{
    for (int i = 0; i < svc_count; i++)
        if (svc_table[i].name[0] && !strcmp(svc_table[i].name, name)) return &svc_table[i];
    return NULL;
}

/* System services of older versions: an inittab line of an old disk must not bring them back */
static bool retired_name(const char *name) { return !strcmp(name, "ntpd") || !strcmp(name, "crond"); }

bool svc_name_reserved(const char *name)
{
    if (retired_name(name)) return true;
    for (int i = 0; i < svc_builtin_count; i++) if (!strcmp(svc_builtins[i].name, name)) return true;
    for (int i = 0; i < app_count(); i++)
        if ((__apps_start[i].flags & CMD_SERVICE) && !strcmp(__apps_start[i].name, name)) return true;
    return false;
}

static bool alive(const struct service *s) { return task_alive(s->pid, s->serial); }

/* Is the service's last task gone for good: collected, its slot free or given to another task? A task that
 * has ended but was not collected yet, or whose end is postponed because it holds a kernel lock, is not
 * gone, and no second instance may be started beside it. */
static bool gone(const struct service *s)
{
    if (s->pid <= 0) return true;               /* never started, or the start failed */
    irq_state_t f = arch_irq_save();
    const struct task *t = &tasks[s->pid];
    bool g = t->serial != s->serial || t->state == T_FREE;
    arch_irq_restore(f);
    return g;
}

bool init_supervising(void)
{
    return init_id >= 0 && task_alive(init_id, init_serial) && init_looping &&
           (!in_pass || ticks - busy_since < INIT_PASS_MAX_MS);     /* asleep between passes is healthy */
}

/* Identity is the task (slot and serial) that init created, never the service's name. Read without a lock,
 * like the listings (kernel/svc.h). */
bool init_started(int id, uint32_t serial)
{
    for (int i = 0; i < svc_count; i++) {
        const struct service *s = &svc_table[i];
        if (s->name[0] && s->state == ST_RUNNING && s->pid == id && s->serial == serial && task_alive(id, serial))
            return true;
    }
    return false;
}

/* End exactly that task: the slot may hold another one by now. False only if the kernel refused (a protected
 * task); a task that is gone already counts as ended. A kill may be postponed: callers go by alive(). */
static bool end_task(int pid, uint32_t serial)
{
    int r = task_kill_serial(pid, serial);
    return r == 0 || r == KILL_NO_TASK;
}

/* Stop its timer and give up its listening socket. Not while its task may still use the socket. */
static void disarm(struct service *s)
{
    svc_listen_close(s->name);
    s->armed = false;
}

static void fail(struct service *s, const char *why, const char *arg)
{
    if (s->pid <= 0 || !alive(s)) disarm(s);     /* not while a task that does not end holds the socket */
    s->state = ST_FAILED;
    ksnprintf(s->reason, sizeof(s->reason), why, arg);
    kprintf("[init] %s: %s\n", s->name, s->reason);
}

/* ---- starting, ending, restarting ---- */

static void ended(struct service *s);

/* How the last task in each slot ended. Written by the exit hook, in whatever task collects the dead one,
 * before the slot is free again. A service that has its task keeps the record itself: while init is still busy
 * starting others, another core can collect the task, give the slot to the next one and collect that too. The
 * table is for a task that is collected before set_task() has told its service about it. */
static struct { uint32_t serial; struct task_exit how; } exits[MAX_TASKS];

static void note_exit(int id, uint32_t serial, const struct task_exit *how)
{
    irq_state_t f = arch_irq_save();
    exits[id].serial = serial;
    exits[id].how = *how;
    for (int i = 0; i < svc_count; i++) {
        struct service *s = &svc_table[i];
        if (s->pid == id && s->serial == serial) { s->how = *how; s->exit_known = true; }
    }
    arch_irq_restore(f);
}

/* The service's new task, which may have ended already */
static void set_task(struct service *s, int pid, uint32_t serial)
{
    irq_state_t f = arch_irq_save();
    s->pid = pid;
    s->serial = serial;
    s->exit_known = pid > 0 && pid < MAX_TASKS && exits[pid].serial == serial;
    if (s->exit_known) s->how = exits[pid].how;
    arch_irq_restore(f);
}

static bool exit_record(const struct service *s, struct task_exit *how)
{
    irq_state_t f = arch_irq_save();
    bool found = s->exit_known;
    *how = s->how;
    arch_irq_restore(f);
    return found;
}

/* sshd listens where /etc/ssh/sshd_config says, not on the port of its definition */
static uint16_t listen_port(const struct service *s)
{
    if (strcmp(s->name, "sshd") || s->owner != SO_SYSTEM) return s->def.listen_port;
    sshd_config_load();
    return sshd_cfg.port;
}

/* An app's task runs only while the signed-in user allows it ("Run in the background"). Asking never shows a
 * question: not yet asked is not allowed. */
static bool permitted(struct service *s)
{
    char id[SVC_FULL_NAME_MAX];
    s->denied = s->owner == SO_APP && seat_uid >= 0 &&
                sbx_query(svc_app_id(s, id), seat_uid, SBX_BACKGROUND) != SBX_ALLOW;
    return !s->denied;
}

/* Is every service this one names in "after" running, about to, or waiting for its turn? */
static bool requirements_met(struct service *s)
{
    for (int i = 0; i < s->def.nafter; i++) {
        const struct service *r = svc_find(s->def.after[i]);
        if (!r || (r->state != ST_RUNNING && r->state != ST_STARTING && r->state != ST_WAITING)) {
            fail(s, "requirement %s is not running", s->def.after[i]);
            return false;
        }
    }
    return true;
}

/* Let a service wait: for a connection ("demand"), or for its time ("timer"; "every" runs at once when the
 * timer was not counting). */
/* MeoOS's own network servers open their port for the local network while they are enabled; any other
 * service that listens needs a firewall rule (docs/network/firewall.md) */
static bool opens_port(const struct service *s)
{
    return s->owner == SO_SYSTEM && (!strcmp(s->def.cmd, "sshd") || !strcmp(s->def.cmd, "httpd"));
}

static void arm(struct service *s)
{
    if (s->def.start == SS_DEMAND) {
        if (svc_is_program(s->def.cmd)) { fail(s, "a program cannot be started on demand yet%s", ""); return; }
        int r = svc_listen_open(s->name, s->def.listen_addr, listen_port(s), s->def.idle_exit);
        if (r) {
            fail(s, r == SVC_LISTEN_FULL ? "too many services wait for connections%s" : "cannot listen on its port%s", "");
            return;
        }
        if (opens_port(s)) fw_service_open(s->name, FW_PROTO_TCP, listen_port(s), false);
    } else if (!s->armed) {
        s->due_us = platform_time_us();
    }
    s->armed = true;
    s->state = ST_WAITING;
}

static void start_now(struct service *s)
{
    if (s->unusable) { s->state = ST_FAILED; return; }
    if (s->owner == SO_APP && (s->updating || seat_uid < 0 || !permitted(s))) { s->state = ST_OFF; return; }
    if (!gone(s)) { fail(s, "its old task has not ended%s", ""); return; }     /* never two instances */
    if (!requirements_met(s)) return;
    if (s->def.start == SS_DEMAND) svc_listen_hand(s->name, true);
    uint32_t serial = 0;
    bool program = s->process = svc_is_program(s->def.cmd);
    if (!program && s->def.user[0] && strcmp(s->def.user, "root")) {
        fail(s, "a command of the kernel runs as root, not %s", s->def.user);
        return;
    }
    if (!program && s->def.mem_pages) kprintf("[init] %s: mem_max is ignored for a command of the kernel\n", s->name);
    int pid = program ? svc_spawn_program(s, (int)(s - svc_table), &serial)
                      : shell_spawn_serial(s->def.cmd, &console_tty, s->name, &serial);     /* the serial comes with the pid */
    set_task(s, pid, serial);
    s->since = ticks;
    s->reason[0] = 0;
    if (s->pid == SVC_NO_USER) { fail(s, "there is no user %s", s->def.user); return; }
    if (s->pid < 0) {                   /* no free task or no memory: handled like a service that ends at once */
        kprintf("[init] cannot start %s (error %d)\n", s->name, -s->pid);
        ended(s);
        return;
    }
    s->state = ST_RUNNING;
    if (program && s->def.low) svc_lower_priority(s->pid, s->serial);
    if (s->def.essential) {                 /* nobody may end it with kill; only if it still is that task */
        irq_state_t f = arch_irq_save();
        if (alive(s)) task_set_essential(s->pid, true);
        arch_irq_restore(f);
    }
}

/* A service of the signed-in user at its sign-in. A job of the system waits for its first time, some minutes
 * into the session. An app's task starts at once ("login"), waits one period ("timer:<s>") or stays off until
 * "service start" ("manual"). Where there are no programs (no user processes) there are no such services. */
static void session_arm(struct service *s)
{
    bool app = s->owner == SO_APP;
    if (!svc_is_program(s->def.cmd)) return;
    if (app && (s->updating || !permitted(s))) { disarm(s); s->state = ST_OFF; return; }
    s->uid = (uint16_t)seat_uid;
    s->skipped = s->held = false;
    s->fails = 0;
    if (app && s->def.start != SS_TIMER) {
        if (s->def.start == SS_LOGIN) start_now(s); else s->state = ST_OFF;
        return;
    }
    s->armed = true;
    s->due_us = platform_time_us() + (uint64_t)(app ? s->def.every_s : SVC_SESSION_FIRST_S) * 1000000u;
    s->state = ST_WAITING;
}

/* Start a service the way its definition says: at once, or by letting it wait */
static void launch(struct service *s)
{
    if (s->def.session) {
        if (seat_uid >= 0) session_arm(s); else s->state = ST_OFF;
        return;
    }
    if (s->def.start == SS_DEMAND) { if (requirements_met(s)) arm(s); }
    else if (s->def.start == SS_TIMER) { if (requirements_met(s)) arm(s); }
    else start_now(s);
}

/* A service ended and nobody asked it to. For a program the exit record says whether it failed; a command of
 * the kernel leaves none, so its end counts as a failure.
 *  - A program that exits with SVC_EXIT_REFUSED is left failed at once.
 *  - A timer job is done until its next time; one that failed is tried again with the delays first.
 *  - A service on demand that ended because it was idle, or after a long run, waits for the next connection.
 * Otherwise "restart" decides, and the delay before the next start is: none after a long run, else 1 s,
 * doubling up to SVC_BACKOFF_MAX_MS; SVC_FAIL_MAX quick ends in a row leave it failed. */
static void ended(struct service *s)
{
    bool quick = ticks - s->since < SVC_BACKOFF_MAX_MS;
    if (s->process) svc_log_flush((int)(s - svc_table));       /* all it wrote is in the file now */
    struct task_exit how;
    bool known = s->process && exit_record(s, &how);
    bool failed = !known || how.reason != EXIT_NORMAL || how.code != 0;
    s->since = ticks;
    s->last_end = SE_ENDED;
    if (known) {
        s->last_end = SE_EXITED;
        s->end_reason = how.reason;
        s->end_code = how.code;
        if (failed) {                               /* the death record: kernel log and the service's own */
            char line[96];
            ksnprintf(line, sizeof(line), "[init] %s failed: %s %d\n", s->name, svc_exit_name(how.reason), how.code);
            kprintf("%s", line);
            svc_log_line((int)(s - svc_table), line);
        }
    }
    bool demand = s->def.start == SS_DEMAND;
    bool idle = demand && svc_listen_went_idle(s->name);
    if (demand) {
        svc_listen_hand(s->name, false);
        if (!idle) svc_listen_close(s->name);       /* it may have left the socket in any state */
    }
    if (s->unusable) { disarm(s); s->state = ST_FAILED; return; }
    if (known && how.reason == EXIT_NORMAL && how.code == SVC_EXIT_REFUSED) {
        fail(s, "it refused to start (exit %s)", "78");
        return;
    }
    bool job = s->def.start == SS_TIMER;
    if (job) {                                      /* of a command of the kernel nothing is known: it is done */
        bool again = s->process && failed && s->def.restart != SR_NEVER && s->fails + 1 < SVC_FAIL_MAX;
        if (!again) {
            s->fails = 0;
            s->state = s->armed ? ST_WAITING : ST_OFF;
            return;
        }
    } else if (demand) {
        if (s->armed && !idle) arm(s);              /* a new socket; ST_FAILED if the port is gone */
        if (s->state == ST_FAILED) return;
        if (idle || !quick) { s->fails = 0; s->state = s->armed ? ST_WAITING : ST_OFF; return; }
    } else if (s->def.restart == SR_NEVER || (s->def.restart == SR_ON_FAILURE && !failed)) {
        s->state = ST_OFF;
        return;
    }
    s->fails = quick || job ? s->fails + 1 : 0;
    if (s->fails >= SVC_FAIL_MAX && !s->def.essential) {
        fail(s, "ended %s times in a row", "10");
        kprintf("[init] %s is not started again (service start %s)\n", s->name, s->name);
        return;
    }
    if (s->fails > SVC_FAIL_MAX) s->fails = SVC_FAIL_MAX;       /* essential: keeps trying at the longest delay */
    uint32_t delay = 0;
    if (s->fails) {
        delay = s->fails > 6 ? SVC_BACKOFF_MAX_MS : 1000u << (s->fails - 1);
        kprintf("[init] %s ended, restart in %u s\n", s->name, (unsigned)(delay / 1000));
    }
    s->restarts++;
    s->state = ST_STARTING;
    s->deadline = ticks + delay;
}

static void stopped(struct service *s)
{
    s->state = ST_OFF;
    s->last_end = SE_STOPPED;
    s->since = ticks;
    disarm(s);
    if (s->process) svc_log_flush((int)(s - svc_table));
    if (!s->again) return;
    s->again = s->held = false;
    s->fails = 0;
    launch(s);
}

/* Its definition is gone. A service whose task runs is stopped first: the entry stays, listed as stopping,
 * until the task is gone (scan), so that the name cannot be started again beside it. */
static void forget(struct service *s)
{
    if (s->state == ST_RUNNING || s->state == ST_STOPPING) {
        s->state = ST_STOPPING;
        s->leaving = s->held = true;
        s->again = false;
        return;
    }
    disarm(s);
    s->name[0] = 0;                     /* the slot is free; readers skip it */
}

/* ---- loading the definitions ---- */

/* Add or update one service. bad_line != 0: its file is invalid. Returns NULL if it was not taken. */
static struct service *define(const char *name, uint8_t owner, const struct svc_def *d, int bad_line)
{
    struct service *s = svc_find(name);
    if (s && s->seen) {
        kprintf("[init] %s: a service with this name exists, the second definition is ignored\n", name);
        return NULL;
    }
    if (!s) {
        for (int i = 0; i < svc_count && !s; i++) if (!svc_table[i].name[0]) s = &svc_table[i];
        if (!s && svc_count < SVC_MAX) s = &svc_table[svc_count++];
        if (!s) { kprintf("[init] too many services, %s is not added\n", name); return NULL; }
        memset(s, 0, sizeof(*s));
        strlcpy(s->name, name, sizeof(s->name));
        s->def.enabled = true;          /* until its file says otherwise, also if the file is bad */
    }
    s->seen = true;
    s->leaving = false;                 /* defined again while its old task was still ending */
    s->owner = owner;
    s->unusable = bad_line != 0;
    if (bad_line) ksnprintf(s->reason, sizeof(s->reason), "bad file, line %d", bad_line);
    else {
        if (s->state == ST_WAITING && memcmp(&s->def, d, sizeof(*d))) { disarm(s); s->state = ST_OFF; s->rearm = true; }
        s->def = *d;
    }
    if (!bad_line && d->later) {        /* a start mode or user that this version cannot provide */
        s->unusable = true;
        strlcpy(s->reason, "needs a later version of the system", sizeof(s->reason));
    }
    return s;
}

static void default_def(struct svc_def *d, const char *cmd, uint8_t restart)
{
    memset(d, 0, sizeof(*d));
    strlcpy(d->cmd, cmd, sizeof(d->cmd));
    d->start = SS_BOOT;
    d->restart = restart;
    d->enabled = true;
}

static int read_text(const char *path, char *buf, int max)
{
    int fd = vfs_open(path, VO_READ), n = 0;
    if (fd >= 0) { n = vfs_read(fd, buf, (uint32_t)max - 1); vfs_close(fd); }
    buf[n > 0 ? n : 0] = 0;
    return fd < 0 ? fd : n;
}

static bool has_builtin(const char *name)
{
    for (int i = 0; i < svc_builtin_count; i++) if (!strcmp(svc_builtins[i].name, name)) return true;
    return false;
}

static void load_builtins(char *buf)
{
    struct svc_def d;
    for (int i = 0; i < svc_builtin_count; i++) {
        strlcpy(buf, svc_builtins[i].text, SVC_FILE_MAX + 1);
        define(svc_builtins[i].name, SO_SYSTEM, &d, svc_parse(buf, &d, true));
    }
    for (int i = 0; i < app_count(); i++) {         /* SERVICE() apps without a definition of their own */
        const struct cmd *c = &__apps_start[i];
        if (!(c->flags & CMD_SERVICE) || has_builtin(c->name)) continue;    /* not svc_find(): a reload */
        default_def(&d, c->name, SR_ALWAYS);
        define(c->name, SO_SYSTEM, &d, 0);
    }
}

/* /etc/services.d/<name>.svc. As for the crontab: root's file, not writable by anybody else. */
static void load_dir(char *buf)
{
    char name[VNAME_MAX];
    PATH_BUF(path);
    if (!path) return;
    struct vdirent de;
    struct svc_def d;
    int dir = vfs_opendir(SVC_DIR);
    if (dir < 0) return;
    while (vfs_readdir(dir, &de) == 1) {
        size_t len = strlen(de.name);
        if (de.type != VT_FILE || len < 5 || strcmp(de.name + len - 4, ".svc")) continue;
        strlcpy(name, de.name, sizeof(name));
        name[len - 4] = 0;
        if (!svc_name_ok(name)) { kprintf("[init] %s/%s: not a valid service name, ignored\n", SVC_DIR, de.name); continue; }
        if (de.uid != 0 || (de.mode & 022)) {
            kprintf("[init] %s/%s ignored: it must belong to root and not be writable by others\n", SVC_DIR, de.name);
            continue;
        }
        ksnprintf(path, VPATH_MAX, "%s/%s", SVC_DIR, de.name);
        int n = read_text(path, buf, SVC_FILE_MAX + 2);
        int bad = n < 0 || n > SVC_FILE_MAX ? 1 : svc_parse(buf, &d, false);
        const struct service *s = define(name, SO_ADMIN, &d, bad);
        if (s && s->unusable) kprintf("[init] %s: %s\n", name, s->reason);
    }
    vfs_close(dir);
}

static void run_and_wait(const char *cmd, const char *name)
{
    uint32_t serial = 0;
    int pid = shell_spawn_serial(cmd, &console_tty, name, &serial);
    if (pid < 0) { kprintf("[init] cannot start %s\n", name); return; }
    while (task_alive(pid, serial)) task_sleep(20);
}

/* /etc/inittab, "name:action:command". It used to list the system services; those are built in now, so
 * only two kinds of lines still count: "sysinit" (run at boot, one after another) and services that root
 * added ("once", "respawn"). */
static void load_inittab(char *buf, bool boot)
{
    struct svc_def d;
    if (read_text("/etc/inittab", buf, 1024) <= 0) return;
    for (char *line = buf, *next; *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0; else next = line + strlen(line);
        char *action = strchr(line, ':'), *cmd = action ? strchr(action + 1, ':') : NULL;
        if (line[0] == '#' || !cmd) continue;
        *action++ = 0;
        *cmd++ = 0;
        bool once = !strcmp(action, "once");
        if (!strcmp(action, "sysinit")) {
            if (boot) run_and_wait(cmd, line);
        } else if (!once && strcmp(action, "respawn")) {
            kprintf("[init] inittab: unknown action '%s'\n", action);
        } else if (retired_name(line)) {
            continue;
        } else if (svc_name_reserved(line)) {
            const struct service *s = svc_find(line);       /* a line left from an older version: say nothing */
            if (s && strcmp(s->def.cmd, cmd)) kprintf("[init] inittab: %s is a system service, its line is ignored\n", line);
        } else if (!svc_name_ok(line) || strlen(cmd) >= SVC_CMD_MAX) {
            kprintf("[init] inittab: %s: name or command not usable, ignored\n", line);
        } else {
            default_def(&d, cmd, once ? SR_NEVER : SR_ALWAYS);
            define(line, SO_ADMIN, &d, 0);
        }
    }
}

/* The background tasks a package declares (docs/packages/packages.md), each listed as "<app id>.<task>". They run as
 * the signed-in user with fixed limits: nothing but the program and when to start it comes from the package. */
static void define_tasks(const char *id)
{
    struct pkg_task t[PKG_TASKS_MAX];
    struct svc_def d;
    char name[SVC_FULL_NAME_MAX];
    int n = pkg_tasks(id, t, PKG_TASKS_MAX);
    for (int i = 0; i < n; i++) {
        default_def(&d, "", SR_ON_FAILURE);
        ksnprintf(d.cmd, sizeof(d.cmd), "%s/%s/%s", PKG_APPS_DIR, id, t[i].exec);
        d.start = t[i].start == PKG_TASK_LOGIN ? SS_LOGIN : t[i].start == PKG_TASK_TIMER ? SS_TIMER : SS_MANUAL;
        d.every_s = t[i].period_s;
        d.session = d.low = true;
        d.mem_pages = SVC_TASK_MEM_PAGES;
        ksnprintf(name, sizeof(name), "%s.%s", id, t[i].name);
        define(name, SO_APP, &d, 0);
    }
}

static void load_apps(void)
{
    struct pkg_info in;
    for (int i = 0; pkg_list(i, &in) == PKG_OK; i++) define_tasks(in.id);
}

/* Is "word" a whole line of the text? */
static bool listed(const char *text, const char *word)
{
    size_t n = strlen(word);
    for (const char *p = text; (p = strstr(p, word)) != NULL; p += n)
        if ((p == text || p[-1] == '\n') && (p[n] == '\n' || p[n] == 0 || p[n] == '\r')) return true;
    return false;
}

/* The state file decides what starts by itself: "name" switches a service off, "+name" switches on one
 * whose definition says "enabled = no". */
/* The line of the state file that switches the task of an app off: "<app id>.<task>:<uid>" */
static void task_off_line(const struct service *s, char *line, size_t max)
{
    ksnprintf(line, max, "%s:%d", s->name, seat_uid);
}

static void apply_state(struct service *s, const char *state)
{
    if (s->owner == SO_APP) {                           /* the switch of the signed-in user */
        char off[SVC_FULL_NAME_MAX + 8];
        task_off_line(s, off, sizeof(off));
        s->boot_on = seat_uid < 0 || !listed(state, off);
        return;
    }
    char plus[SVC_FULL_NAME_MAX + 1] = "+";
    strlcpy(plus + 1, s->name, sizeof(plus) - 1);
    s->boot_on = s->def.enabled ? !listed(state, s->name) : listed(state, plus);
    if (!strcmp(s->name, "timesync") && listed(state, "ntpd")) s->boot_on = false;     /* its old name */
}

/* Start order from the "after" lists. A service whose list names a missing service, or that is on a
 * dependency cycle (or waits for one), becomes unusable. */
static void resolve_order(void)
{
    bool placed[SVC_MAX] = { false };
    norder = 0;
    for (int i = 0; i < svc_count; i++) {
        struct service *s = &svc_table[i];
        for (int a = 0; s->name[0] && !s->unusable && a < s->def.nafter; a++) {
            if (svc_find(s->def.after[a])) continue;
            s->unusable = true;
            ksnprintf(s->reason, sizeof(s->reason), "requirement %s missing", s->def.after[a]);
            kprintf("[init] %s: %s\n", s->name, s->reason);
        }
    }
    for (bool progress = true; progress; ) {
        progress = false;
        for (int i = 0; i < svc_count; i++) {
            struct service *s = &svc_table[i];
            if (placed[i] || !s->name[0]) continue;
            bool ready = true;
            for (int a = 0; !s->unusable && a < s->def.nafter; a++)
                if (!placed[svc_find(s->def.after[a]) - svc_table]) ready = false;
            if (!ready) continue;
            placed[i] = progress = true;
            order[norder++] = (uint8_t)i;
        }
    }
    for (int i = 0; i < svc_count; i++) {
        struct service *s = &svc_table[i];
        if (placed[i] || !s->name[0]) continue;
        s->unusable = true;
        strlcpy(s->reason, "dependency cycle", sizeof(s->reason));
        kprintf("[init] %s: its \"after\" list is part of a dependency cycle\n", s->name);
        order[norder++] = (uint8_t)i;
    }
}

/* Read every definition. At boot this fills the table and runs the sysinit lines; later ("service reload")
 * it adds new services, drops those whose definition is gone and updates the rest for their next start. */
static void load_all(bool boot)
{
    enum { NEW, USABLE, UNUSABLE };
    uint8_t before[SVC_MAX] = { NEW };
    char *buf = kmalloc(SVC_STATE_MAX > 1024 ? SVC_STATE_MAX : 1024);
    if (!buf) { kprintf("[init] no memory to load the services\n"); return; }
    for (int i = 0; i < svc_count; i++) {
        if (svc_table[i].name[0]) before[i] = svc_table[i].unusable ? UNUSABLE : USABLE;
        svc_table[i].seen = false;
    }
    load_builtins(buf);
    load_dir(buf);
    load_inittab(buf, boot);
    load_apps();
    for (int i = 0; i < svc_count; i++) {
        struct service *s = &svc_table[i];
        if (!s->name[0] || s->seen) continue;
        kprintf("[init] %s: its definition is gone, service removed\n", s->name);
        forget(s);
    }
    read_text(SVC_STATE_FILE, buf, SVC_STATE_MAX);
    for (int i = 0; i < svc_count; i++) if (svc_table[i].name[0]) apply_state(&svc_table[i], buf);
    kfree(buf);
    resolve_order();
    for (int n = 0; n < norder; n++) {
        struct service *s = &svc_table[order[n]];
        bool running = s->state == ST_RUNNING || s->state == ST_STOPPING;
        if (s->unusable) { if (!running) { disarm(s); s->state = ST_FAILED; } continue; }
        if (before[order[n]] == UNUSABLE && s->state == ST_FAILED) s->state = ST_OFF;      /* the file was repaired */
        bool by_itself = s->def.start == SS_BOOT || s->def.start == SS_DEMAND || s->def.start == SS_TIMER || s->def.session;
        if ((by_itself && s->boot_on && before[order[n]] == NEW) || s->rearm) launch(s);
        s->rearm = false;
    }
}

/* ---- requests from other tasks ---- */

static int replace_state(const char *text, uint32_t len)
{
    int fd = vfs_open(SVC_STATE_FILE ".new", VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) return fd;
    int r = vfs_write(fd, text, len);
    if (r >= 0) r = r == (int)len ? vfs_fsync(fd) : VE_NOSPC;
    int c = vfs_close(fd);
    if (r >= 0) r = c;
    if (r >= 0) r = vfs_rename(SVC_STATE_FILE ".new", SVC_STATE_FILE);
    if (r < 0) {
        vfs_remove(SVC_STATE_FILE ".new");
        return r;
    }
    return vfs_sync();                          /* reported as done: on the disk */
}

/* Rewrite the state file: without the lines of `name` (a service, or with a final '.' every task of an app)
 * and with the line `add`, if there is one. The file is written only if that changes it, and not at all when the
 * line would not fit into what is read back: VE_NOSPC. The new content is written beside the file and renamed
 * over it, so a full disk or a power cut leaves every switch as it was. */
static int rewrite_state(const char *name, const char *add)
{
    /* `name` with a leading ':' stands for every line of that user */
    size_t max = SVC_STATE_MAX + 2 * SVC_FULL_NAME_MAX, len = 0, n = strlen(name);
    char *old = kmalloc(SVC_STATE_MAX + max), *out = old ? old + SVC_STATE_MAX : NULL;
    bool changed = add != NULL;
    if (!old) return VE_NOMEM;
    int got = read_text(SVC_STATE_FILE, old, SVC_STATE_MAX);
    if (got < 0 && got != VE_NOENT) {           /* rewriting what could not be read would lose it */
        kfree(old);
        return got;
    }
    for (char *line = old, *next; *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0; else next = line + strlen(line);
        const char *of = line + (*line == '+');
        size_t of_n = strlen(of);
        if (!*line || !strcmp(of, name) || (name[n - 1] == '.' && !strncmp(of, name, n)) ||
            (name[0] == ':' && of_n > n && !strcmp(of + of_n - n, name)) ||
            (!strcmp(name, "timesync") && !strcmp(line, "ntpd"))) { changed = true; continue; }
        len += (size_t)ksnprintf(out + len, max - len, "%s\n", line);
    }
    if (add) len += (size_t)ksnprintf(out + len, max - len, "%s\n", add);
    if (add && len >= SVC_STATE_MAX) {          /* read_text() keeps one byte for the end of the string */
        kfree(old);
        return VE_NOSPC;
    }
    int r = changed ? replace_state(out, (uint32_t)len) : 0;
    kfree(old);
    return r;
}

static int set_boot(struct service *s, bool on)
{
    char add[SVC_FULL_NAME_MAX + 8];
    int r;
    if (s->owner == SO_APP) {
        task_off_line(s, add, sizeof(add));
        r = rewrite_state(add, on ? NULL : add);
    } else {
        ksnprintf(add, sizeof(add), "%s%s", on ? "+" : "", s->name);
        r = rewrite_state(s->name, on != s->def.enabled ? add : NULL);
    }
    if (!r) s->boot_on = on;
    return r;
}

static int do_start(struct service *s)
{
    if (s->unusable) return SVC_E_UNUSABLE;
    if (s->state == ST_RUNNING) return 0;
    if (s->state == ST_STOPPING) { s->again = true; return 0; }
    s->held = false;
    s->fails = 0;
    if (s->state == ST_WAITING && s->def.start == SS_DEMAND) return 0;
    if (s->def.session) {
        const char *why = seat_uid < 0 ? "no one is signed in" : s->updating ? "its app is being replaced" :
                          !permitted(s) ? "it may not run in the background" : NULL;
        if (why) { strlcpy(s->reason, why, sizeof(s->reason)); return SVC_E_UNUSABLE; }
        s->uid = (uint16_t)seat_uid;
    }
    s->state = ST_OFF;
    if (s->def.start == SS_DEMAND) launch(s);          /* "started" means: waits for a connection */
    else if (s->def.start == SS_TIMER) {                /* runs now, and then by its timer */
        launch(s);
        if (s->state == ST_WAITING) {
            s->due_us = platform_time_us() + (uint64_t)s->def.every_s * 1000000u;
            start_now(s);
        }
    } else start_now(s);
    return s->state == ST_FAILED ? SVC_E_UNUSABLE : 0;
}

static void do_stop(struct service *s, bool again)
{
    s->held = true;
    s->again = again;
    if (s->state == ST_RUNNING) s->state = ST_STOPPING;         /* the task is ended by the next scan */
    else if (s->state == ST_STARTING || s->state == ST_WAITING) stopped(s);
}

/* Start an automatic service of the session again, if somebody is signed in */
static void resume(struct service *s)
{
    if (seat_uid < 0 || !s->boot_on) return;
    if (s->state == ST_STOPPING) s->again = true;       /* armed once its task is gone */
    else if (s->state != ST_RUNNING) launch(s);
}

static int handle(int op, const char *name, int *err)
{
    struct svc_def d;
    struct service *s = svc_find(name);
    *err = 0;
    if (op == SVC_RELOAD) { load_all(false); return 0; }
    if (op == SVC_ADD && !s && svc_name_ok(name)) {             /* a legacy package with a service was installed */
        default_def(&d, name, SR_ALWAYS);
        if ((s = define(name, SO_SYSTEM, &d, 0)) != NULL) s->boot_on = true;
    }
    if (!s) return SVC_E_NONE;
    if (s->owner == SO_APP && seat_uid < 0 &&
        (op == SVC_ENABLE || op == SVC_DISABLE || op == SVC_SWITCH_ON || op == SVC_SWITCH_OFF)) {
        strlcpy(s->reason, "no one is signed in", sizeof(s->reason));     /* there is no user to store it for */
        return SVC_E_UNUSABLE;
    }
    switch (op) {
    case SVC_ADD:
    case SVC_START:   return do_start(s);
    case SVC_STOP:    do_stop(s, false); return 0;
    case SVC_RESTART: if (s->state == ST_WAITING && s->def.start == SS_DEMAND) { do_stop(s, true); return 0; }
                      if (s->state != ST_RUNNING) return do_start(s);
                      do_stop(s, true); return 0;
    case SVC_ENABLE:
    case SVC_DISABLE: *err = set_boot(s, op == SVC_ENABLE); return *err ? SVC_E_FILE : 0;
    case SVC_REMOVE:  if (svc_name_reserved(name)) return SVC_E_NONE;
                      forget(s); return 0;
    case SVC_SWITCH_ON:
    case SVC_SWITCH_OFF:
        if (s->owner != SO_APP) return SVC_E_NONE;
        if ((*err = set_boot(s, op == SVC_SWITCH_ON)) != 0) return SVC_E_FILE;
        if (op == SVC_SWITCH_OFF) do_stop(s, false);
        else if (!s->updating) resume(s);
        return 0;
    }
    return SVC_E_NONE;
}

/* ---- the request slot (include/service.h) ---- */

static struct task *init_self;          /* the init task, once it runs */

/* A request made by init itself (a hook that init calls at boot or while it serves another request) cannot
 * wait for init: it is run on the spot. Such a call must not use the staging memory of the request that is
 * open at that moment, which holds as long as it is a request of another subsystem. */
static bool by_init(void) { return current_task == init_self; }

void init_request_begin(void)
{
    if (by_init()) return;
    for (;;) {
        irq_state_t f = arch_irq_save();
        bool mine = !req.owner;
        if (mine) { req.owner = current_task->id; req.owner_serial = current_task->serial; }
        arch_irq_restore(f);
        if (mine) break;
        task_sleep(10);
    }
}

int init_request_run(int (*fn)(void))
{
    if (by_init()) return fn();
    /* Published last, and seen by init (which may be in a pass on another core and looks without a lock) only
     * together with everything the caller wrote into the slot and its staging memory before this. */
    __atomic_store_n(&req.fn, fn, __ATOMIC_RELEASE);
    init_wake();
    sem_wait(&req.done);
    return req.result;
}

void init_request_end(void)
{
    if (by_init()) return;
    irq_state_t f = arch_irq_save();
    req.owner = 0;
    arch_irq_restore(f);
    init_wake();                        /* init ends tasks only while nobody holds the slot */
}

static int service_request(void) { return handle(req.op, req.name, &req.err); }

int svc_request(int op, const char *name, int *err)
{
    int e = 0;
    if (by_init()) {                    /* not through req: an open request of another task owns those fields */
        int r = handle(op, name ? name : "", &e);
        if (err) *err = e;
        return r;
    }
    init_request_begin();
    req.op = op;
    strlcpy(req.name, name ? name : "", sizeof(req.name));
    int r = init_request_run(service_request);
    if (err) *err = req.err;
    init_request_end();
    return r;
}

/* Is a task of the app (NULL: a service of the session) still running or being ended? Read without a lock. */
static bool still_runs(const char *id)
{
    for (int i = 0; i < svc_count; i++) {
        const struct service *s = &svc_table[i];
        if (s->name[0] && (id ? svc_of_app(s, id) : s->def.session) && (s->state == ST_RUNNING || s->state == ST_STOPPING))
            return true;
    }
    return false;
}

/* Init ends tasks in its own loop, so whoever needs them gone waits here, after the request slot is free */
static void wait_stopped(const char *id, uint32_t ms)
{
    for (uint32_t t0 = ticks; still_runs(id) && ticks - t0 < ms; ) task_sleep(10);
}

/* ---- the login's hooks (include/session.h) ----
 * Sign-in starts and arms the user's services; sign-out stops them and drops their timers, before the
 * session's tasks are ended. The alarm table follows the session in the same way (kernel/alarm.c). */
static int session_apply(void)
{
    seat_uid = seat_next;
    char *state = kmalloc(SVC_STATE_MAX);
    if (state) read_text(SVC_STATE_FILE, state, SVC_STATE_MAX);
    for (int i = 0; i < svc_count; i++) {
        struct service *s = &svc_table[i];
        if (!s->name[0] || !s->def.session || s->unusable) continue;
        s->denied = false;                              /* the next user has grants of their own */
        if (s->owner == SO_APP) {                       /* and switches; unreadable: stays off */
            if (state) apply_state(s, state);
            else s->boot_on = false;
        }
        if (seat_uid < 0) {
            if (s->state == ST_RUNNING || s->state == ST_STARTING || s->state == ST_WAITING) do_stop(s, false);
            s->again = false;
        } else resume(s);
    }
    kfree(state);
    return 0;
}

static void session_change(int uid)
{
    init_request_begin();
    seat_next = uid;
    init_request_run(session_apply);
    init_request_end();
}

static int removed_uid;              /* written by the owner of the request slot */
static int user_forget(void)
{
    char suffix[8];
    ksnprintf(suffix, sizeof(suffix), ":%d", removed_uid);
    return rewrite_state(suffix, NULL);                 /* a later account with this uid starts clean */
}

void svc_user_removed(int uid)
{
    init_request_begin();
    removed_uid = uid;
    init_request_run(user_forget);
    init_request_end();
}

void svc_session_start(int uid)
{
    session_change(uid);
    alarm_session_start(uid);
    driver_notice_session(uid);
}

void svc_session_end(int uid)
{
    session_change(-1);
    wait_stopped(NULL, SVC_SESSION_STOP_MS);    /* what is left after this is ended with the session's tasks */
    alarm_session_end(uid);
}

/* ---- permissions ----
 * The sandbox tells of every change, in whatever task made it: only take a note and wake init. */
static volatile bool grants_changed;

static void grant_changed(const char *app_id, int uid, int perm, bool allowed)
{
    if (perm != SBX_BACKGROUND) return;
    __atomic_store_n(&grants_changed, true, __ATOMIC_RELEASE);
    init_wake();
}

static void apply_grants(void)
{
    for (int i = 0; i < svc_count && seat_uid >= 0; i++) {
        struct service *s = &svc_table[i];
        if (!s->name[0] || s->owner != SO_APP || s->updating) continue;
        bool was = s->denied;
        if (permitted(s)) { if (was) resume(s); }
        else {
            if (s->state == ST_RUNNING || s->state == ST_STARTING || s->state == ST_WAITING) do_stop(s, false);
            s->again = false;
        }
    }
}

/* ---- the installer's hooks (include/service.h) ---- */
static char hook_id[PKG_ID_MAX];        /* belongs to the owner of the request slot */

static int tasks_stop(void)
{
    for (int i = 0; i < svc_count; i++) {
        struct service *s = &svc_table[i];
        if (!s->name[0] || !svc_of_app(s, hook_id)) continue;
        s->updating = true;
        do_stop(s, false);
    }
    return 0;
}

static int tasks_reload(void)
{
    char *state = kmalloc(SVC_STATE_MAX);
    if (state) read_text(SVC_STATE_FILE, state, SVC_STATE_MAX);
    for (int i = 0; i < svc_count; i++) {
        struct service *s = &svc_table[i];
        if (s->name[0] && svc_of_app(s, hook_id)) s->seen = s->updating = false;
    }
    define_tasks(hook_id);
    for (int i = 0; i < svc_count; i++) {
        struct service *s = &svc_table[i];
        if (!s->name[0] || !svc_of_app(s, hook_id)) continue;
        if (!s->seen) { forget(s); continue; }
        if (state) apply_state(s, state);
        resume(s);
    }
    kfree(state);
    return 0;
}

static int tasks_remove(void)
{
    char prefix[PKG_ID_MAX + 1];
    for (int i = 0; i < svc_count; i++)
        if (svc_table[i].name[0] && svc_of_app(&svc_table[i], hook_id)) forget(&svc_table[i]);
    ksnprintf(prefix, sizeof(prefix), "%s.", hook_id);
    return rewrite_state(prefix, NULL);                 /* a later package of this id starts clean */
}

static void pkg_hook(const char *id, int (*fn)(void))
{
    init_request_begin();
    strlcpy(hook_id, id, sizeof(hook_id));
    init_request_run(fn);
    init_request_end();
}

void svc_pkg_stopping(const char *id)
{
    pkg_hook(id, tasks_stop);
    if (!by_init()) wait_stopped(id, SVC_STOP_MAX_MS);
}

void svc_pkg_installed(const char *id) { pkg_hook(id, tasks_reload); }
void svc_pkg_removed(const char *id)   { pkg_hook(id, tasks_remove); }

/* How many tasks of the app the table has room for. Read without a lock: only installs add tasks, one at a
 * time. */
int svc_pkg_room(const char *id)
{
    int room = SVC_MAX;
    for (int i = 0; i < svc_count; i++)
        if (svc_table[i].name[0] && !svc_of_app(&svc_table[i], id)) room--;
    return room;
}

void init_service_add(const char *name)    { svc_request(SVC_ADD, name, NULL); }
void init_service_remove(const char *name) { svc_request(SVC_REMOVE, name, NULL); }

/* ---- the init task ---- */

static void sooner(uint32_t *next, uint64_t ms)
{
    if (ms > SVC_WAIT_MAX_MS) ms = SVC_WAIT_MAX_MS;
    if (!ms) ms = 1;
    if (!*next || ms < *next) *next = (uint32_t)ms;
}

/* The time of a timer job has come */
static void fire(struct service *s)
{
    if (s->state == ST_WAITING) { if (gone(s)) { s->skipped = false; start_now(s); } }
    else if (!s->skipped) {
        s->skipped = true;
        kprintf("[init] %s still runs, its timer is skipped\n", s->name);
    }
}

/* One pass over the table. Returns the milliseconds until something is due, 0 if nothing is. */
static uint32_t scan(void)
{
    uint32_t next = 0;
    irq_state_t f = arch_irq_save();        /* owner and serial belong together: read and clear them as one */
    if (req.owner && !task_alive(req.owner, req.owner_serial)) {    /* the asking task was killed meanwhile */
        req.fn = NULL;
        req.done.count = 0;
        req.owner = 0;
    }
    arch_irq_restore(f);
    if (__atomic_exchange_n(&grants_changed, false, __ATOMIC_ACQUIRE)) apply_grants();
    int (*fn)(void) = __atomic_load_n(&req.fn, __ATOMIC_ACQUIRE);      /* pairs with init_request_run() */
    if (fn) {
        req.result = fn();
        req.fn = NULL;
        sem_post(&req.done);
    }
    /* Not while a request is open: the asking task may be the service that has to end (a service that asks
     * for its own restart), and it must give the slot back first. It wakes init when it has. */
    bool may_kill = !req.owner;
    struct datetime d;
    uint32_t minute_ms;
    if (cron_minute(&d, &minute_ms)) {          /* a new minute: the cron timers and the crontab */
        for (int i = 0; i < svc_count; i++) {
            struct service *s = &svc_table[i];
            if (s->name[0] && s->armed && s->def.start == SS_TIMER && !s->def.every_s && cron_matches(&s->def.sched, &d))
                fire(s);
        }
        cron_run_crontab(&d);
    }
    if (minute_ms) sooner(&next, minute_ms);
    for (int i = 0; i < svc_count; i++) {
        struct service *s = &svc_table[i];
        if (!s->name[0]) continue;
        if (s->state == ST_RUNNING && gone(s)) ended(s);        /* collected: its exit record is in */
        if (s->state == ST_STOPPING) {
            if (!s->ending) {
                if (!may_kill) continue;                    /* the asking task gives the slot back and wakes init */
                if (!end_task(s->pid, s->serial)) {         /* refused: a task the kernel protects */
                    s->state = ST_RUNNING;
                    s->held = s->again = s->leaving = false;
                    continue;
                }
                s->ending = true;
                s->deadline = ticks + SVC_STOP_MAX_MS;
            }
            /* The service counts as stopped, and may be started again, only when the task is gone. Collecting
             * a task wakes init (task_reap); while a stop is pending init also looks every 100 ms. */
            int32_t left = (int32_t)(s->deadline - ticks);
            if (gone(s)) {
                s->ending = false;
                if (s->leaving) { disarm(s); s->name[0] = 0; continue; }
                stopped(s);
            } else if (left <= 0) {
                s->ending = s->again = s->leaving = false;
                fail(s, "its task does not end%s", "");
                continue;
            } else {                                        /* look again soon, only while a stop is pending: the */
                uint32_t again = left < 100 ? (uint32_t)left : 100;     /* loop of init collects dead tasks itself */
                if (!next || again < next) next = again;
                continue;
            }
        }
        if (s->state == ST_STARTING) {
            int32_t left = (int32_t)(s->deadline - ticks);
            if (left > 0) { if (!next || (uint32_t)left < next) next = (uint32_t)left; }
            else if (gone(s)) { if (s->def.start == SS_DEMAND) arm(s); else start_now(s); }
            else if (!next || next > 10) next = 10;         /* ended a moment ago and not collected yet */
        }
        if (s->state == ST_WAITING && s->def.start == SS_DEMAND) {
            if (!gone(s)) sooner(&next, 10);            /* it ended a moment ago and is not collected yet */
            else if (svc_listen_pending(s->name)) start_now(s);
        }
        if (s->armed && s->def.start == SS_TIMER && s->def.every_s) {
            uint64_t now = platform_time_us();
            if (now >= s->due_us) {
                s->due_us = now + (uint64_t)s->def.every_s * 1000000u;
                fire(s);
            }
            sooner(&next, (s->due_us - now) / 1000 + 1);
        }
        if (s->state == ST_STARTING && !next) next = 1;         /* its start failed: the delay is set, look again */
    }
    uint32_t logged = svc_log_due();
    if (logged) sooner(&next, logged);
    uint32_t alarm = alarm_poll();              /* fire what is due; milliseconds until the next alarm */
    if (alarm && (!next || alarm < next)) next = alarm;
    return next;
}

#ifdef CONFIG_MODULES
static void start_input(void *arg) { (void)arg; (void)vinput_init(); }
#endif

void init_task(void *arg)
{
    init_self = current_task;
    init_id = current_task->id;
    init_serial = current_task->serial;
    if (task_exit_hook(note_exit)) kprintf("[init] no exit hook is free: ends of programs count as failures\n");
    splash_start_task();                        /* before the mount: it watches for a boot that hangs */
    splash_step(SPLASH_MULTITASKING);
    vfs_mount_root();
    splash_step(SPLASH_STORAGE);
    users_init();
    cacerts_init();             /* the certificates of this image, before anything makes a connection */
    splash_step(SPLASH_USERS);
    net_init();
    splash_step(SPLASH_NETWORK);
#ifdef CONFIG_MODULES
    modules_init();             /* the drivers that are files of their own, before their layers start them */
    net_drivers_start();
    /* Now, not with the display server: Esc during the boot must have a driver to reach. In a task of its own: a
     * fault of a USB class driver ends the task it runs in, and a hub takes a while to report its devices. */
    if (task_create("input", start_input, NULL, 8192, 3, NULL) < 0) kprintf("[init] no task: input starts with the display server\n");
#endif
    if (!drivers_start(DRIVER_GPU)) gpu_virtio_init();      /* the display server asks for the native display later */
#ifdef CONFIG_AUDIO
    audio_init();           /* sound: only in a build with AUDIO=1 until it is tested (docs/system/audio-design.md) */
#endif
    pkg_boot();                                 /* finish or undo an app install that a power cut interrupted */
    splash_step(SPLASH_PACKAGES);
    if (sbx_on_change(grant_changed)) kprintf("[init] the sandbox takes no listener: app tasks miss changes of permission\n");
    load_all(true);
    splash_step(SPLASH_SERVICES);
#ifdef CONFIG_MODULES
    modules_boot_done();
#endif
    alarm_boot();               /* arms the alarms of root; a sign-in takes over with the user's (svc_session_start) */
    for (;;) {
        busy_since = ticks;
        in_pass = init_looping = true;
        uint32_t next = scan();
        in_pass = false;
        sem_wait_timeout(&wake, next);          /* 0 = until somebody wakes init */
        irq_state_t f = arch_irq_save();
        wake.count = 0;                         /* several wake-ups are served by one scan */
        arch_irq_restore(f);
    }
}
