#pragma once
#include "kernel.h"
#include "vfs.h"                    /* VPATH_MAX */

/* Bytes of one command line, the final 0 included: typed at a prompt, given to a terminal or started as a launch.
 * It holds two paths of full length and the command. Too long for a stack: kept on the heap. */
#define CMDLINE_MAX (2 * VPATH_MAX + 64)

/* Bytes of kernel stack of a task that runs an interactive shell (console, pty, SSH). "su" runs its shell inside
 * the task it was typed in, so a few levels of it must fit; cmd_su refuses when the next one would not. */
#define SHELL_STACK 16384

struct cmd {
    const char *name;
    const char *usage;
    const char *help;
    int (*fn)(struct tty *t, int argc, char **argv);    /* built-in command: runs inside the shell's task */
    uint8_t flags;
    uint16_t stack;                         /* apps: stack size in bytes (0 = default) */
    int (*main)(int argc, char **argv);     /* app from apps/ (see c3os.h): runs as a task of its own */
};

#define CMD_ROOT    1   /* only root may run it */
#define CMD_SERVICE 2   /* app that init starts at boot and keeps running */
#define CMD_PROCESS 4   /* a program that runs as a user process (proc/exec.c), not code of the kernel */

/* Apps register themselves by placing a struct cmd in the "apps" linker section (the APP() macro) */
extern const struct cmd __apps_start[], __apps_end[];
int  app_run(const struct cmd *c, struct tty *t, int argc, char **argv);    /* in the foreground, as a new task */
int  app_call(const struct cmd *c, struct tty *t, int argc, char **argv);   /* inside the current (background) task */

/* A command could not write one of its own files: if t is the tty of a pipeline stage, the pipeline fails
 * even when that stage is not the last one (shell/sh_pipe.c). */
void sh_stage_write_failed(struct tty *t);

/* The terminal behind a command, for a program that needs keys while its input is something else, as a pager in a
 * pipeline does (proc/sys_tty.c). The shell stays the only reader of the terminal and hands the keys on, so
 * Ctrl-C still ends the command. open: false when the output of t does not go to a terminal or nobody can hand
 * on keys. read: waits for one key at least. console: the tty the output ends up on. */
bool sh_console_open(struct tty *t);                    /* a pipeline stage (shell/sh_pipe.c) */
int  sh_console_read(struct tty *t, void *buf, int n);
struct tty *sh_console(struct tty *t);
bool app_console_open(struct tty *t);                   /* a command that runs alone (kernel/app.c) */
int  app_console_read(struct tty *t, void *buf, int n);
bool sh_output_is_file(struct tty *t);                  /* "> file" in front of t (shell/sh_interp.c) */
extern const struct cmd init_cmds[];
extern const struct cmd firewall_cmds[];
static inline int app_count(void) { return (int)(__apps_end - __apps_start); }
/* The commands of a driver module, which lie in its own bytes; they are gone when it is lost (kernel/module.c). */
bool commands_register(const struct cmd *from, const struct cmd *end);
void commands_module_lost(const void *start, size_t size);
const struct cmd *shell_app_at(int n);          /* the linked-in apps, then the modules' commands; NULL: no more */

extern const struct cmd user_cmds[];
extern const struct cmd net_cmds[];
extern const struct cmd net_service_cmds[];
extern const struct cmd httpd_cmds[];
extern const struct cmd time_cmds[];        /* date, timesync, crontab, ... (shell/cmd_time.c) */
const struct cmd *shell_find_cmd(const char *name);
bool shell_word_reserved(const char *word);      /* handled by the interpreter itself: a built-in (exit, read, ...) or a keyword (if, do, ...) */
bool shell_is_builtin(const char *name);     /* a builtin of the shell language (xargs, time, export, ...) */
int  shell_cmd_count(void);
const struct cmd *shell_cmd_at(int i);
int  shell_read_line(struct tty *t, char *buf, int max, bool echo);
/* Ask on t for an administrator and the password; on true the consent for action on target (include/session.h) is
 * this task's. A kernel command only. (shell/cmd_user.c) */
bool shell_ask_admin(struct tty *t, const char *action, const char *target);
int  shell_last_status(void);               /* exit status of the last command the calling task ran */

extern const struct cmd sys_cmds[];
extern const struct cmd fs_cmds[];
extern const struct cmd text_cmds[];        /* echo, grep, sort, cut, ... (shell/cmd_text.c) */
extern const struct cmd script_cmds[];      /* test, true, false, sort, uniq: for scripts and pipes */
extern const struct cmd platform_cmds[];    /* board-specific commands, from soc/<soc>/ */
const struct cmd *const *shell_cmd_tables(void);
int  shell_stdin_read(struct tty *t, void *buf, int n);    /* piped input of a text tool; 0 at the end of the data */
