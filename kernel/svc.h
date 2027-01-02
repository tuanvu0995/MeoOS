/* Service manager internals, shared by kernel/init.c (the table and its only writer), kernel/svc_file.c (the
 * service file parser and the built-in definitions) and kernel/svc_cmd.c (the "service" command and
 * /proc/services). Nothing outside these files includes this header; the public part is
 * include/service.h. Format, states and rules: docs/system/services.md and docs/system/services-design.md.
 *
 * Locking: only the init task writes svc_table. Other tasks ask for changes with svc_request().
 * The listings (the service command, /proc/services) read the table without a lock, on purpose: an entry
 * never moves, holds no pointer, and every value a reader uses as an index is in range in every byte
 * pattern init can leave behind, so the worst case is one line that mixes old and new fields. A lock would
 * have to be taken by init around every write. */
#pragma once
#include "kernel.h"
#include "clock.h"
#include "users.h"

#define SVC_MAX        32       /* services in the table */
#define SVC_NAME_MAX   16       /* bytes of a name, with the final 0 */
#define SVC_FULL_NAME_MAX 48    /* ... of the name of an app's task, "<app id>.<task>" */
#define SVC_TASK_MEM_PAGES (32u * 1024 * 1024 / 4096)   /* the fixed memory limit of an app's task */
#define SVC_SESSION_STOP_MS 2000    /* a log out waits this long for the session's services to end */
#define SVC_CMD_MAX    96       /* bytes of "exec args", with the final 0 */
#define SVC_AFTER_MAX  4        /* names in one "after" list */
#define SVC_FILE_MAX   512      /* bytes of a service file */
#define SVC_REASON_MAX 40       /* bytes of the text that says why a service is failed */

#define SVC_DIR        "/etc/services.d"
#define SVC_STATE_FILE "/etc/services.off"  /* "name" = off at boot, "+name" = on although enabled = no,
                                                * "app.task:uid" = switched off by that user */
#define SVC_STATE_MAX  4096     /* bytes of the state file that are read; it is never written longer than that */

#define SVC_BACKOFF_MAX_MS 60000    /* longest delay before a restart; also the uptime that clears the count */
#define SVC_EXIT_REFUSED   78       /* a program that exits with this is not started again */
#define SVC_FAIL_MAX       10       /* quick ends in a row before a service is left failed */
#define SVC_SESSION_FIRST_S 300     /* a job of the signed-in user first runs this long after the sign-in */
#define SVC_WAIT_MAX_MS  3600000    /* init looks again at least this often while a timer is armed */
#define SVC_STOP_MAX_MS     5000     /* a task that was ended must be gone after this long, or the service is failed */

enum svc_start   { SS_MANUAL, SS_BOOT, SS_DEMAND, SS_TIMER, SS_LOGIN };
enum svc_restart { SR_NEVER, SR_ON_FAILURE, SR_ALWAYS };
enum svc_state   { ST_OFF, ST_STARTING, ST_RUNNING, ST_STOPPING, ST_FAILED, ST_WAITING };
enum svc_owner   { SO_SYSTEM, SO_ADMIN, SO_APP };      /* APP: a task a package declares */
enum svc_end     { SE_NONE, SE_ENDED, SE_STOPPED, SE_EXITED };      /* EXITED: a program, see end_reason */

/* What a service file says */
struct svc_def {
    char    cmd[SVC_CMD_MAX];                       /* command line: "exec args" */
    char    after[SVC_AFTER_MAX][SVC_NAME_MAX];
    uint8_t nafter;
    uint8_t start;                                  /* enum svc_start */
    uint8_t restart;                                /* enum svc_restart */
    bool    enabled;                                /* false: off until "service enable" */
    bool    essential;                              /* never left failed; built-in definitions only */
    bool    later;                                  /* valid, but needs a stage that is not built yet */
    bool    session;                                /* "user = session": runs as whoever is signed in */
    bool    low;                                    /* "cpu = low": below everything a user sees; programs only */
    uint32_t mem_pages;                             /* "mem_max" in 4 KB pages, 0 = no limit; programs only */
    uint32_t log_max;                               /* "log_max" in bytes, 0 = SVC_LOG_MAX_DEFAULT */
    char    user[USER_NAME_MAX];                    /* "user": empty = root. Only a program can run as another */
    uint32_t listen_addr;                           /* "listen": IPv4 address in network order, 0 = any */
    uint16_t listen_port;                           /* 0: no TCP port named */
    uint32_t idle_exit;                             /* seconds, 0 = never */
    uint32_t every_s;                               /* "every <n>m", or a task's "timer:<s>"; 0: the timer is 'sched' */
    struct cron_schedule sched;                     /* "timer" with five cron fields */
};

struct service {
    char     name[SVC_FULL_NAME_MAX];               /* empty = free slot */
    struct svc_def def;
    uint8_t  owner;                                 /* enum svc_owner */
    uint8_t  state;                                 /* enum svc_state */
    uint8_t  last_end;                              /* enum svc_end */
    uint8_t  fails;                                 /* quick ends in a row */
    bool     unusable;                              /* bad file or bad "after": never started, see reason */
    bool     boot_on;                               /* starts automatically (state file and "enabled") */
    bool     held;                                  /* stopped by "service stop": no restart */
    bool     again;                                 /* start again when the stop is complete (restart) */
    bool     ending;                                /* ST_STOPPING: the task was told to end; 'deadline' bounds the wait */
    bool     leaving;                               /* its definition is gone: the entry is freed when the task is */
    bool     seen;                                  /* found by the load pass that is running */
    bool     process;                               /* the last start was of a program */
    uint8_t  end_reason;                            /* SE_EXITED: EXIT_* of include/kernel.h, and */
    int16_t  end_code;                              /* the code that goes with it */
    bool     armed;                                 /* its timer counts, or init holds its listening socket */
    bool     rearm;                                 /* reload changed it while it waited: launch it again */
    bool     skipped;                               /* a timer fired while it still ran, and this was logged */
    bool     denied;                                /* SO_APP: the signed-in user has not allowed it to run */
    bool     updating;                              /* SO_APP: its package is being replaced: not started */
    uint64_t due_us;                                /* "every": platform_time_us() of the next run */
    uint16_t restarts;                              /* since boot */
    uint16_t uid;                                   /* def.session: the user of the session it is armed for */
    int      pid;
    uint32_t serial;                                /* of the task, see task_alive() */
    struct task_exit how;                           /* how that task ended, valid if exit_known: written by the exit */
    bool     exit_known;                            /* hook, in whatever task collects the dead one, on any core */
    uint32_t since;                                 /* tick of the last start or end */
    uint32_t deadline;                              /* ST_STARTING: tick at which it is started; ST_STOPPING: see ending */
    char     reason[SVC_REASON_MAX];                /* why it is failed */
};

extern struct service svc_table[SVC_MAX];
extern int svc_count;                               /* slots in use or used before, never shrinks */

/* ---- kernel/svc_file.c ---- */
struct svc_builtin { const char *name, *text; };
extern const struct svc_builtin svc_builtins[];
extern const int svc_builtin_count;
bool svc_name_ok(const char *name);
int  svc_parse(char *text, struct svc_def *d, bool builtin);    /* 0, or the number of the bad line; changes text */

/* ---- kernel/svc_listen.c: the listening sockets of services started on demand. Init calls these. ---- */
#define SVC_LISTEN_MAX 4        /* lwIP has 10 netconns for the whole system */
enum { SVC_LISTEN_FULL = -1, SVC_LISTEN_FAILED = -2 };
int  svc_listen_open(const char *name, uint32_t addr, uint16_t port, uint32_t idle_s);   /* 0 or SVC_LISTEN_* */
void svc_listen_close(const char *name);                    /* not while the service's task may use it */
bool svc_listen_pending(const char *name);                  /* is a connection waiting to be accepted? */
void svc_listen_hand(const char *name, bool handed);        /* the next task with this name may take the socket */
bool svc_listen_went_idle(const char *name);                /* did it end because it had nothing to do? (once) */
int  svc_listen_port(const char *name);                     /* 0 if init holds no socket for it */

/* ---- kernel/svc_proc.c: services that are programs ---- */
enum { SVC_NO_USER = -1000, SVC_TOO_MANY_ARGS = -1001 };     /* beside the negative errnos of proc_spawn() */
struct service;
bool svc_is_program(const char *cmd);
const char *svc_exit_name(int reason);                  /* "exit", "fault", "killed", "limit", "nostart" */
int  svc_spawn_program(const struct service *s, int slot, uint32_t *serial);     /* pid, or < 0; its log included */
void svc_lower_priority(int pid, uint32_t serial);      /* "cpu = low" */

/* ---- kernel/svc_log.c: the log of a service that is a program ---- */
#define SVC_LOG_DIR         "/var/log/services"
#define SVC_LOG_MAX_DEFAULT 65536u
#define SVC_LOG_BUF         1024u       /* output of one service that may wait in memory */
#define SVC_LOG_DELAY_MS    1000u       /* and for how long */
#define SVC_LOG_PATH_MAX    (sizeof(SVC_LOG_DIR) + 2 * SVC_FULL_NAME_MAX + 14)
/* For init: make the log ready for a process of that user and give the terminal to start it with. per_user: a
 * directory for each user, see kernel/svc_log.c */
struct tty *svc_log_open(int slot, const char *name, uint32_t max, uint16_t uid, uint16_t gid, bool per_user);
void svc_log_line(int slot, const char *line);                         /* init's own line, after svc_log_open() */
void svc_log_path(const char *name, int owner, bool old, char *path, size_t n);      /* owner -1: not per user */
void svc_log_flush(int slot);                                          /* append what waits now */
uint32_t svc_log_due(void);             /* for init: append what is due; ms until the next is, 0 = nothing waits */

/* ---- kernel/init.c ---- */
enum svc_op { SVC_START, SVC_STOP, SVC_RESTART, SVC_ENABLE, SVC_DISABLE, SVC_RELOAD, SVC_ADD, SVC_REMOVE,
              SVC_SWITCH_ON, SVC_SWITCH_OFF };      /* an app task's switch: enable and start, or disable and stop */
enum { SVC_E_NONE = -1, SVC_E_UNUSABLE = -2, SVC_E_FILE = -3 };    /* no such service; see reason; see *err */
int  svc_request(int op, const char *name, int *err);   /* ask init to do it and wait; 0 or SVC_E_* */
struct service *svc_find(const char *name);

/* Is this a task of that app? */
static inline bool svc_of_app(const struct service *s, const char *id)
{
    size_t n = strlen(id);
    return s->owner == SO_APP && !strncmp(s->name, id, n) && s->name[n] == '.';
}
/* The app of a task: the part of its name before the dot */
static inline const char *svc_app_id(const struct service *s, char id[SVC_FULL_NAME_MAX])
{
    strlcpy(id, s->name, SVC_FULL_NAME_MAX);
    id[strcspn(id, ".")] = 0;
    return id;
}
