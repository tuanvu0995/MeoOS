/* The "service" command and /proc/services: the views of the service table and the requests to init.
 * This code runs in the task of whoever asks. It only reads svc_table; every change is a request that the
 * init task carries out (svc_request in kernel/init.c). */
#include "kernel.h"
#include "vfs.h"
#include "shell.h"
#include "reliab.h"
#include "service.h"
#include "proc.h"
#include "session.h"
#include "svc.h"

#define USAGE (-2)

static const char *state_name(const struct service *s)
{
    static const char *const names[] = { "off", "starting", "running", "stopping", "failed", "waiting" };
    if (s->state != ST_OFF) return names[s->state];
    return !s->boot_on ? "disabled" : s->denied ? "not-allowed" : "off";
}

static const char *owner_name(const struct service *s, char id[SVC_FULL_NAME_MAX])
{
    return s->owner == SO_APP ? svc_app_id(s, id) : s->owner == SO_SYSTEM ? "system" : "admin";
}

/* state_name() in words, for a person */
static const char *state_text(const struct service *s)
{
    const char *n = state_name(s);
    return !strcmp(n, "not-allowed") ? "not allowed" : n;
}

static const char *start_name(const struct service *s)
{
    static const char *const names[] = { "manual", "boot", "demand", "timer", "login" };
    return names[s->def.start];
}

/* One word: "-", "ended" (a command of the kernel: nothing more is known), "stopped", or for a program
 * "exit:<code>", "fault", "killed", "limit", "nostart:<errno>" */
static const char *end_name(const struct service *s, char *buf, size_t n)
{
    static const char *const names[] = { "-", "ended", "stopped", "?" };
    if (s->last_end != SE_EXITED) return names[s->last_end & 3];
    if (s->end_reason == EXIT_NORMAL || s->end_reason == EXIT_NOSTART)
        ksnprintf(buf, n, "%s:%d", svc_exit_name(s->end_reason), s->end_code);
    else strlcpy(buf, svc_exit_name(s->end_reason), n);
    return buf;
}

static unsigned uptime_s(const struct service *s)
{
    return s->state == ST_RUNNING ? (unsigned)((ticks - s->since) / 1000) : 0;
}

/* Seconds since it ended, or "-": it never has, or it is running */
static const char *ended_s(const struct service *s, char *buf, size_t n)
{
    if (s->last_end == SE_NONE || s->state == ST_RUNNING || s->state == ST_STOPPING) return "-";
    ksnprintf(buf, n, "%u", (unsigned)((ticks - s->since) / 1000));
    return buf;
}

/* One line per service; fields are separated by one space and OWNER stays last (docs/system/services.md) */
int init_proc_services(char *b, int max)
{
    int n = ksnprintf(b, (size_t)max, "NAME STATE PID START RESTARTS LAST_END UPTIME_S RSS_KB BOOT ENDED_S OWNER\n");
    const struct proc *p = proc_current();      /* a sandboxed app learns of no other app */
    for (int i = 0; i < svc_count; i++) {
        const struct service *s = &svc_table[i];
        char pid[8] = "-", end[16], ago[12], id[SVC_FULL_NAME_MAX];
        if (!s->name[0]) continue;
        if (s->owner == SO_APP && p && !p->is_system && !svc_of_app(s, p->app_id)) continue;
        if (s->state == ST_RUNNING || s->state == ST_STOPPING) ksnprintf(pid, sizeof(pid), "%d", s->pid);
        int len = ksnprintf(b + n, (size_t)(max - n), "%s %s %s %s %u %s %u 0 %s %s %s\n", s->name, state_name(s), pid,
                            start_name(s), (unsigned)s->restarts, end_name(s, end, sizeof(end)), uptime_s(s), s->boot_on ? "on" : "off",
                            ended_s(s, ago, sizeof(ago)), owner_name(s, id));
        if (len >= max - n) { b[n] = 0; break; }        /* no room for the whole line: leave it out */
        n += len;
    }
    return n;
}

static void list(struct tty *t)
{
    tputs(t, "NAME            STATE      PID  AT BOOT  RESTARTS  LAST END\n");
    for (int i = 0; i < svc_count; i++) {
        const struct service *s = &svc_table[i];
        if (!s->name[0]) continue;
        tprintf(t, "%-15s %-9s ", s->name, state_text(s));
        if (s->state == ST_RUNNING || s->state == ST_STOPPING) tprintf(t, "%4d", s->pid); else tputs(t, "   -");
        char end[16];
        tprintf(t, "  %-7s  %8u  %s\n", s->boot_on ? "on" : "off", (unsigned)s->restarts, end_name(s, end, sizeof(end)));
    }
}

static void status(struct tty *t, const struct service *s)
{
    static const char *const restart[] = { "never", "on-failure", "always" };
    char id[SVC_FULL_NAME_MAX];
    tprintf(t, "%s: %s", s->name, state_text(s));
    if (s->state == ST_RUNNING) tprintf(t, ", pid %d, up %u s", s->pid, uptime_s(s));
    if (s->state == ST_STARTING) tprintf(t, ", next start in %d s", (int)(s->deadline - ticks + 999) / 1000);
    if (s->state == ST_FAILED) tprintf(t, " (%s)", s->reason);
    tprintf(t, "\n  owner %s, start %s, restart %s, at boot %s%s\n", owner_name(s, id),
            start_name(s), restart[s->def.restart], s->boot_on ? "on" : "off", s->def.essential ? ", essential" : "");
    char end[16];
    tprintf(t, "  restarts %u, last end %s\n", (unsigned)s->restarts, end_name(s, end, sizeof(end)));
    if (s->unusable) return;
    if (s->def.start == SS_DEMAND)
        tprintf(t, "  listen: tcp port %d, idle exit %u s\n", svc_listen_port(s->name) ? svc_listen_port(s->name) : s->def.listen_port,
                (unsigned)s->def.idle_exit);
    if (s->def.start == SS_TIMER && s->def.every_s)
        tprintf(t, s->owner == SO_APP ? "  timer: every %u s\n" : "  timer: every %u min\n",
                (unsigned)(s->owner == SO_APP ? s->def.every_s : s->def.every_s / 60));
    if (s->owner == SO_APP) tputs(t, "  runs as the signed-in user, who must allow it to run in the background\n");
    else if (s->def.session)
        tprintf(t, "  runs as the signed-in user, first %u min after the sign-in\n", (unsigned)(SVC_SESSION_FIRST_S / 60));
    tprintf(t, "  command: %s\n", s->def.cmd);
    if (s->def.nafter) {
        tputs(t, "  after:");
        for (int i = 0; i < s->def.nafter; i++) tprintf(t, " %s", s->def.after[i]);
        tputs(t, "\n");
    }
}

int svc_switch_task(const char *name, bool on)
{
    int err = 0;
    return svc_request(on ? SVC_SWITCH_ON : SVC_SWITCH_OFF, name, &err);
}

static bool print_file(struct tty *t, const char *path, const char *only)
{
    char *buf = kmalloc(513);
    int fd = buf ? vfs_open(path, VO_READ) : -1, n, have = 0;
    while (fd >= 0 && (n = vfs_read(fd, buf + have, (uint32_t)(512 - have))) > 0) {
        if (!only) { t->write(t, buf, n); continue; }
        have += n;
        buf[have] = 0;
        char *line = buf, *next;
        while ((next = strchr(line, '\n')) != NULL || (have == 512 && line == buf)) {
            if (next) *next = 0;
            if (strstr(line, only)) tprintf(t, "%s\n", line);
            line = next ? next + 1 : buf + have;
        }
        have -= (int)(line - buf);
        memmove(buf, line, (size_t)have);
    }
    if (fd >= 0) vfs_close(fd);
    kfree(buf);
    return fd >= 0;
}

/* A program has log files of its own. A command of the kernel prints into the kernel log, where its lines
 * start with "[name]". */
static void show_log(struct tty *t, const char *name)
{
    char path[SVC_LOG_PATH_MAX], mark[SVC_FULL_NAME_MAX + 3];
    const struct service *s = svc_find(name);
    if (s) svc_log_flush((int)(s - svc_table));
    int owner = s && s->def.session ? s->uid : -1;      /* of the session job: the log of its last user */
    svc_log_path(name, owner, true, path, sizeof(path));
    bool own = print_file(t, path, NULL);
    svc_log_path(name, owner, false, path, sizeof(path));
    own = print_file(t, path, NULL) || own;
    if (own) return;
    syslog_flush();
    ksnprintf(mark, sizeof(mark), "[%s]", name);
    print_file(t, "/var/log/messages.0", mark);
    print_file(t, "/var/log/messages", mark);
}

static int cmd_service(struct tty *t, int argc, char **argv)
{
    static const char *const ops[] = { "start", "stop", "restart", "enable", "disable" };    /* as enum svc_op */
    int err = 0, op = 0, uid = current_task->uid;
    /* Root only, except that the signed-in user may switch and control the tasks of apps */
    if (uid) {
        const struct service *a = argc == 3 ? svc_find(argv[2]) : NULL;
        bool own = a && a->owner == SO_APP && session_state() == SESSION_ACTIVE && session_uid() == uid &&
                   (!strcmp(argv[1], "start") || !strcmp(argv[1], "stop") || !strcmp(argv[1], "enable") || !strcmp(argv[1], "disable"));
        if (!own) { tputs(t, "service: Permission denied\n"); return -1; }
    }
    if (argc == 1) { list(t); return 0; }
    if (argc == 2 && !strcmp(argv[1], "reload")) return svc_request(SVC_RELOAD, NULL, NULL);
    if (argc != 3) return USAGE;
    const struct service *s = svc_find(argv[2]);
    if (!s) { tprintf(t, "service: no service named %s\n", argv[2]); return -1; }
    if (!strcmp(argv[1], "status")) { status(t, s); return 0; }
    if (!strcmp(argv[1], "log")) { show_log(t, s->name); return 0; }
    while (op < 5 && strcmp(argv[1], ops[op])) op++;
    if (op == 5) return USAGE;
    /* Essential services are not ended by hand: those declared so, and those whose task the kernel protects */
    if ((op == SVC_STOP || op == SVC_RESTART) &&
        (s->def.essential || (s->state == ST_RUNNING && task_alive(s->pid, s->serial) && task_essential(s->pid)))) {
        tprintf(t, "service: %s is an essential system task, it cannot be stopped\n", s->name);
        return -1;
    }
    switch (svc_request(op, argv[2], &err)) {
    case 0:              return 0;
    case SVC_E_UNUSABLE: tprintf(t, "service: %s: %s\n", s->name, s->reason); break;
    case SVC_E_FILE:     tprintf(t, "service: %s: %s\n", SVC_STATE_FILE, vfs_strerror(err)); break;
    default:             tprintf(t, "service: no service named %s\n", argv[2]);
    }
    return -1;
}

const struct cmd init_cmds[] = {
    { "service", "[status|log|start|stop|restart|enable|disable <name>] | reload", "list or control background services", cmd_service, 0, 0, NULL },
    { NULL, NULL, NULL, NULL, 0, 0, NULL }
};
