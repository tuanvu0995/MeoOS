/* System commands */
#include "kernel.h"
#include "reliab.h"
#include "shell.h"
#include "vfs.h"
#include "clock.h"

#define USAGE (-2)

static char state_char(int s)
{
    switch (s) {
    case T_READY: case T_RUNNING: return 'R';
    case T_SLEEPING: case T_BLOCKED: return 'S';
    case T_ZOMBIE: return 'Z';
    default: return '?';
    }
}

static int cmd_help(struct tty *t, int argc, char **argv)
{
    static const char *const titles[] = { "Files", "Text", "System", "Users", "Network", "Services", "Services", "Hardware", "Services", "Packages", "Scripts", "Time", "Network" };
    const struct cmd *const *tabs = shell_cmd_tables();
    for (int i = 0; tabs[i]; i++) {
        tprintf(t, "%s:\n", i < (int)(sizeof(titles) / sizeof(titles[0])) ? titles[i] : "Other");
        for (const struct cmd *c = tabs[i]; c->name; c++)
            tprintf(t, "  %-9s %-30s %s\n", c->name, c->usage, c->help);
    }
    if (app_count()) tputs(t, "Apps (from apps/):\n");
    const struct cmd *c;
    for (int i = 0; (c = shell_app_at(i)); i++)
        tprintf(t, "  %-9s %-30s %s%s\n", c->name, c->usage, c->help, c->flags & CMD_SERVICE ? " (service)" : "");
    tputs(t, "Archives (programs):\n  tar, gzip, gunzip, zcat, zip, unzip (docs/system/archive-commands.md)\n");
    tputs(t, "Shell builtins:\n"
             "  xargs [-n N] [cmd]   run cmd with the words of the input as arguments\n"
             "  time cmd             run cmd and print how long it took\n"
             "  env, set, export, unset, read VAR, shift, exit [n], break, continue, history, sh file [args], . file\n"
             "Shell language (details: docs/system/shell-commands.md):\n"
             "  a | b | c        pipe            a && b, a || b   run b if a succeeded / failed\n"
             "  a ; b            in turn         a &              run in the background (prints the PID)\n"
             "  a > f, a >> f    write / append  a < f   read from f      a 2> f, 2>> f, 2>&1, >&2   error messages\n"
             "  *.txt, ?, [a-z]  file names      ~  home directory        $(cmd), `cmd`   the output of cmd\n"
             "  NAME=value, $NAME, ${NAME}, $?, $#, $0-$9, $@, $((1+2)), 'text', \"text\", \\x\n"
             "  if c; then ..; elif c; then ..; else ..; fi     while c; do ..; done     for x in a b; do ..; done\n"
             "  # comment; /etc/profile runs at login, /etc/rc at boot\n"
             "  keys: Left/Right/Home/End/Delete edit the line, Up/Down history, Ctrl-W word, Ctrl-K to the end, Ctrl-U whole line,\n"
             "        Ctrl-L clear, Ctrl-C stops the running command, pipeline or loop, Ctrl-D logout\n");
    return 0;
}

/* Row i of the task list: the task table, then the idle tasks of cores 1 and up, which are not in the
 * table and are shown as idle1, idle2, ... under the numbers MAX_TASKS and up (as in /proc/tasks).
 * NULL for a row to skip. */
#define TASK_ROWS (MAX_TASKS + MAX_CPUS - 1)
static const struct task *task_row(int i, char name[16])
{
    const struct task *k = i < MAX_TASKS ? &tasks[i] : cpus[i - MAX_TASKS + 1].online ? cpus[i - MAX_TASKS + 1].idle : NULL;
    if (!k || k->state == T_FREE || k->state == T_NEW || k->state == T_ENDED) return NULL;
    if (i < MAX_TASKS) strlcpy(name, k->name, 16);
    else ksnprintf(name, 16, "idle%d", i - MAX_TASKS + 1);
    return k;
}

static int cmd_ps(struct tty *t, int argc, char **argv)
{
    char name[16];
    tputs(t, "  PID   UID PRI S      STACK        TIME COMMAND\n");
    for (int i = 0; i < TASK_ROWS; i++) {
        const struct task *k = task_row(i, name);
        if (!k) continue;
        uint32_t cs = (uint32_t)(task_runtime_all(k) / 10000);      /* centiseconds */
        tprintf(t, "%5d %5u %3d %c %5u/%-5u %4u:%02u.%02u %s\n", i, (unsigned)k->uid, k->prio, state_char(k->state),
                (unsigned)task_stack_used(k), (unsigned)k->stack_size,
                (unsigned)(cs / 6000), (unsigned)(cs / 100 % 60), (unsigned)(cs % 100), name);
    }
    return 0;
}

static int count_tasks(void)
{
    int n = 0;
    for (int i = 0; i < MAX_TASKS; i++)
        if (tasks[i].state != T_FREE && tasks[i].state != T_NEW && tasks[i].state != T_ENDED) n++;
    return n;
}

static void print_uptime(struct tty *t)
{
    uint32_t s = ticks / TICK_HZ;
    if (s >= 86400) tprintf(t, "%u day%s, ", (unsigned)(s / 86400), s / 86400 == 1 ? "" : "s");
    tprintf(t, "%02u:%02u:%02u", (unsigned)(s / 3600 % 24), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
}

static int cmd_top(struct tty *t, int argc, char **argv)
{
    uint32_t rounds = 0;
    uint64_t before[TASK_ROWS];
    char name[16];
    if (argc == 3 && !strcmp(argv[1], "-n")) { if (!parse_u32(argv[2], &rounds)) return USAGE; }
    else if (argc != 1) return USAGE;
    for (uint32_t r = 0; !rounds || r < rounds; r++) {
        for (int i = 0; i < TASK_ROWS; i++) {
            const struct task *k = task_row(i, name);
            before[i] = k ? task_runtime_all(k) : 0;
        }
        uint64_t t0 = platform_time_us();
        task_sleep(1000);
        uint64_t span = platform_time_us() - t0;
        size_t total, used, big;
        uint32_t blocks;
        heap_stats(&total, &used, &big, &blocks);
        if (!rounds) tputs(t, "\x1b[2J\x1b[H");
        tputs(t, "top - up ");
        print_uptime(t);
        tprintf(t, ", %d tasks\n", count_tasks());
        tprintf(t, "KiB Mem: %u total, %u used, %u free\n", (unsigned)(total / 1024), (unsigned)(used / 1024),
                (unsigned)((total - used) / 1024));
        tputs(t, "  PID PRI S  %CPU COMMAND\n");       /* percent of one core */
        for (int i = 0; i < TASK_ROWS; i++) {
            const struct task *k = task_row(i, name);
            if (!k) continue;
            uint32_t permille = (uint32_t)((task_runtime_all(k) - before[i]) * 1000 / span);
            if (permille > 1000) permille = 1000;
            tprintf(t, "%5d %3d %c %3u.%u %s\n", i, k->prio, state_char(k->state),
                    (unsigned)(permille / 10), (unsigned)(permille % 10), name);
        }
        if (t->avail(t)) { tty_getc(t); break; }
    }
    return 0;
}

static int cmd_free(struct tty *t, int argc, char **argv)
{
    size_t total, used, big;
    uint32_t blocks, div = 1024;
    if (argc == 2 && !strcmp(argv[1], "-b")) div = 1;
    else if (argc != 1) return USAGE;
    heap_stats(&total, &used, &big, &blocks);
    tputs(t, "          total        used        free     largest\n");
    tprintf(t, "Mem: %10llu  %10llu  %10llu  %10llu\n", (unsigned long long)(total / div), (unsigned long long)(used / div),
            (unsigned long long)((total - used) / div), (unsigned long long)(big / div));
    return 0;
}

static int cmd_uptime(struct tty *t, int argc, char **argv)
{
    uint32_t now = time_now();
    if (now) {                              /* " 10:53:02 up ...", as on Unix, once the time is known */
        struct datetime d;
        time_to_date(time_local(now), &d);
        tprintf(t, " %02u:%02u:%02u", (unsigned)d.hour, (unsigned)d.minute, (unsigned)d.second);
    }
    tputs(t, " up ");
    print_uptime(t);
    tprintf(t, ", %d tasks\n", count_tasks());
    return 0;
}

/* What /proc/power holds, one "key=value" per line */
static int cmd_battery(struct tty *t, int argc, char **argv)
{
    char b[512];
    platform_power_status(b, sizeof b);
    tputs(t, b);
    return 0;
}

/* What /proc/sensors holds */
static int cmd_sensors(struct tty *t, int argc, char **argv)
{
    char b[640];
    tputs(t, platform_sensors_status(b, sizeof b) ? b : "no sensors\n");
    return 0;
}

static int cmd_dmesg(struct tty *t, int argc, char **argv)
{
    char *buf = kmalloc(KLOG_SIZE);
    if (!buf) { tputs(t, "out of memory\n"); return -1; }
    int n = klog_read(buf, KLOG_SIZE);
    t->write(t, buf, n);
    kfree(buf);
    return 0;
}

static int cmd_reboot(struct tty *t, int argc, char **argv)
{
    tputs(t, "Rebooting...\n");
    system_shutdown(true);
}

static int cmd_poweroff(struct tty *t, int argc, char **argv)
{
    tputs(t, "Shutting down...\n");
    system_shutdown(false);
}

static int cmd_uname(struct tty *t, int argc, char **argv)
{
    const char *f = argc > 1 ? argv[1] : "-s";
    if (!strcmp(f, "-a")) tprintf(t, "MeoOS meoos %s #%s %s %s\n", C3OS_VERSION, os_build, ARCH_NAME, platform_name);
    else if (!strcmp(f, "-s")) tputs(t, "MeoOS\n");
    else if (!strcmp(f, "-n")) tputs(t, "meoos\n");
    else if (!strcmp(f, "-r")) tputs(t, C3OS_VERSION "\n");
    else if (!strcmp(f, "-v")) tprintf(t, "#%s\n", os_build);
    else if (!strcmp(f, "-m")) tputs(t, ARCH_NAME "\n");
    else return USAGE;
    return 0;
}

static int cmd_hostname(struct tty *t, int argc, char **argv)
{
    char name[64] = "meoos\n";
    int fd = vfs_open("/etc/hostname", VO_READ);
    if (fd >= 0) {
        int n = vfs_read(fd, name, sizeof(name) - 1);
        vfs_close(fd);
        if (n > 0) name[n] = 0;
    }
    tputs(t, name);
    return 0;
}

static int cmd_kill(struct tty *t, int argc, char **argv)
{
    uint32_t id;
    const char *arg = argv[argc - 1];
    if (argc < 2 || argc > 3 || (argc == 3 && argv[1][0] != '-') || !parse_u32(arg, &id)) return USAGE;
    if (id == (uint32_t)current_task->id) { tputs(t, "kill: cannot kill the running shell\n"); return -1; }
    /* the kernel decides (task_kill): essential system tasks and other users' tasks are refused there */
    int err = id < MAX_TASKS ? task_kill((int)id) : KILL_NO_TASK;
    if (err) { tprintf(t, "kill: (%u) - %s\n", (unsigned)id, task_kill_strerror(err)); return -1; }
    return 0;
}

/* "sleep 2" or "sleep 0.5"; Ctrl-C ends it (status 130) */
static int cmd_sleep(struct tty *t, int argc, char **argv)
{
    uint32_t ms = 0;
    const char *s = argc == 2 ? argv[1] : "";
    if (!*s) return USAGE;
    for (; *s >= '0' && *s <= '9'; s++) ms = ms * 10 + (uint32_t)(*s - '0');
    ms *= 1000;
    if (*s == '.') {
        uint32_t scale = 100;
        for (s++; *s >= '0' && *s <= '9' && scale; s++, scale /= 10) ms += (uint32_t)(*s - '0') * scale;
    }
    if (*s || ms > 86400u * 1000) return USAGE;
    struct tty *term = t->term ? t->term : t;
    bool poll = !t->pipe && !(current_task->flags & TF_BG) && term->avail;
    uint32_t end = ticks + ms;
    while ((int32_t)(end - ticks) > 0) {
        uint32_t left = end - ticks;
        task_sleep(left < 50 ? left : 50);
        while (poll && term->avail(term) > 0) {
            int c = tty_getc(term);
            if (c == 0x03 || c < 0) { tputs(term, "^C\n"); return 130; }
        }
    }
    return 0;
}

static int cmd_clear(struct tty *t, int argc, char **argv)
{
    tputs(t, "\x1b[2J\x1b[H");
    return 0;
}

static void burn_task(void *arg)
{
    uint32_t end = ticks + (uint32_t)(uintptr_t)arg * TICK_HZ;
    volatile uint32_t x = 0;
    while ((int32_t)(ticks - end) < 0) x = x + 1;
    (void)x;
}

static int cmd_burn(struct tty *t, int argc, char **argv)
{
    uint32_t sec = 5;
    if (argc > 1 && !parse_u32(argv[1], &sec)) return USAGE;
    int id = task_create("burn", burn_task, (void *)(uintptr_t)sec, 1024, 1, t);
    if (id < 0) { tputs(t, "burn: cannot create task\n"); return -1; }
    tprintf(t, "[%d] burning CPU for %u s\n", id, (unsigned)sec);
    return 0;
}

static void crash_task(void *arg)
{
    __asm__ volatile(".word 0");    /* illegal instruction */
}

static int cmd_crash(struct tty *t, int argc, char **argv)
{
    task_create("crash", crash_task, NULL, 1024, 2, t);
    task_sleep(50);
    return 0;
}

int cmd_wakeups(struct tty *t, int argc, char **argv);      /* shell/cmd_wakeups.c */
int cmd_meoinfo(struct tty *t, int argc, char **argv);      /* shell/cmd_meoinfo.c */

const struct cmd sys_cmds[] = {
    { "help",     "",              "list commands", cmd_help, 0 },
    { "ps",       "",              "list tasks", cmd_ps, 0 },
    { "top",      "[-n count]",    "per-task CPU usage, refreshed every second", cmd_top, 0 },
    { "free",     "[-b]",          "memory usage in KiB (-b: bytes)", cmd_free, 0 },
    { "uptime",   "",              "time since boot", cmd_uptime, 0 },
    { "battery",  "",              "battery, charger and lid", cmd_battery, 0 },
    { "sensors",  "",              "temperatures and fans", cmd_sensors, 0 },
    { "wakeups",  "[seconds]",     "what wakes the processors, per second", cmd_wakeups, 0 },
    { "dmesg",    "",              "kernel log", cmd_dmesg, 0 },
    { "uname",    "[-a|-s|-n|-r|-v|-m]", "system information", cmd_uname, 0 },
    { "meoinfo",  "",              "the MeoOS cat and a summary of the system", cmd_meoinfo, 0 },
    { "hostname", "",              "host name", cmd_hostname, 0 },
    { "kill",     "[-9] <pid>",    "kill a task", cmd_kill, 0 },
    { "sleep",    "<seconds>",     "pause", cmd_sleep, 0 },
    { "clear",    "",              "clear the screen", cmd_clear, 0 },
    { "burn",     "[seconds]",     "spawn a CPU-burning task (scheduler test)", cmd_burn, CMD_ROOT },
    { "crash",    "",              "spawn a faulting task (exception test)", cmd_crash, CMD_ROOT },
    { "reboot",   "",              "restart the system", cmd_reboot, CMD_ROOT },
    { "poweroff", "",              "switch the system off", cmd_poweroff, CMD_ROOT },
    { NULL, NULL, NULL, NULL, 0 }
};
