/* Services that are programs: each runs as a user process of its own, started with proc_spawn(). Whether a
 * definition names a program or a command of the kernel is decided at every start, as the shell decides it:
 * a path, or a name that is no command and that runs as a user process. On a build without user processes
 * nothing is a program. */
#include "svc.h"
#include "shell.h"
#include "proc.h"
#include "pathbuf.h"

/* proc/exec.c provides these where there are user processes */
__attribute__((weak)) bool proc_resolve(const char *name, char *path, int max) { return false; }
__attribute__((weak)) int proc_spawn(const char *name, int argc, char **argv, const struct proc_start *st,
                                     struct tty *tty, uint32_t *serial) { return -1; }

const char *svc_exit_name(int reason)
{
    static const char *const names[] = { "exit", "fault", "killed", "limit", "nostart" };     /* as EXIT_* */
    return (unsigned)reason < sizeof(names) / sizeof(names[0]) ? names[reason] : "?";
}

bool svc_is_program(const char *cmd)
{
    char word[SVC_CMD_MAX];
    PATH_BUF(path);
    if (!path) return false;
    size_t n = strcspn(cmd, " \t");
    memcpy(word, cmd, n);
    word[n] = 0;
    return (strchr(word, '/') || !shell_find_cmd(word)) && proc_resolve(word, path, VPATH_MAX);
}

/* The command line is split at blanks: there is no shell here, so no quoting and no redirection. The process
 * runs as the definition's user, in that user's home, and is labelled with the service's name. A task of an app
 * opens no window, so it can never put a question on the screen. */
int svc_spawn_program(const struct service *s, int slot, uint32_t *serial)
{
    char line[SVC_CMD_MAX], home[sizeof("HOME=") + 48], who[sizeof("USER=") + USER_NAME_MAX];
    char service[sizeof("SERVICE=") + SVC_FULL_NAME_MAX];
    /* the label of an app's task is its own name: the app is in the process already */
    const char *label = s->owner == SO_APP ? strchr(s->name, '.') + 1 : s->name;
    char *argv[16];
    int argc = 0;
    struct user u;
    if (s->def.session ? user_by_uid(s->uid, &u) : user_by_name(s->def.user[0] ? s->def.user : "root", &u)) return SVC_NO_USER;
    strlcpy(line, s->def.cmd, sizeof(line));
    for (char *p = line; *p; ) {
        if (argc == 16) return SVC_TOO_MANY_ARGS;
        argv[argc++] = p;
        p += strcspn(p, " \t");
        if (*p) *p++ = 0;
        p += strspn(p, " \t");
    }
    ksnprintf(home, sizeof(home), "HOME=%s", u.home);
    ksnprintf(who, sizeof(who), "USER=%s", u.name);
    ksnprintf(service, sizeof(service), "SERVICE=%s", s->name);
    struct proc_start st = { .env = { home, who, service }, .cwd = u.home, .uid = u.uid, .gid = u.gid,
                             .label = label, .mem_max = s->def.mem_pages,
                             .no_window = s->owner == SO_APP,
                             .app_task = s->owner == SO_APP };
    return proc_spawn(argv[0], argc, argv, &st, svc_log_open(slot, s->name, s->def.log_max, u.uid, u.gid, s->def.session), serial);
}

/* One priority below every app: it gets the processor only when nothing a user sees wants it. The scheduler
 * reads the priority at each pick, so it may be changed while the task runs or waits. */
void svc_lower_priority(int pid, uint32_t serial)
{
    irq_state_t f = arch_irq_save();
    if (pid > 0 && pid < MAX_TASKS && tasks[pid].serial == serial) task_prio_lower(&tasks[pid], 1);
    arch_irq_restore(f);
}
