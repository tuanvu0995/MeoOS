/* pgrp.h - process groups and the foreground group of a terminal (proc/pgrp.c, kernel/app.c). */
#pragma once
#include "kernel.h"

struct proc;

int  pgrp_of(const struct task *t);             /* the group of a process, by its first task */
bool pgrp_may_join(int g);                      /* a group with a member that is the caller's own */
long pgrp_foreground(struct proc *p, uint64_t arg);         /* ioctl TIOCGPGRP */
long pgrp_set_foreground(struct proc *p, uint64_t arg);     /* ioctl TIOCSPGRP */
/* The signal to every process of group g that `from` may reach. How many it reached. */
int  signal_group(struct proc *from, int g, int sig);
/* The terminal's Ctrl-C: to every process of group g that descends from `program`, the one the shell runs. How many
 * there are, also those that the terminal's user may not signal. */
int  signal_foreground(const struct task *program, int g, int sig);

/* kernel/app.c: the foreground group of the terminal that app_run() watches. app_tty_foreground(): -1 when t is
 * no such terminal. */
int  app_tty_foreground(const struct tty *t);
int  app_tty_program(const struct tty *t);      /* the program app_run() runs there; only for such a terminal */
void app_tty_set_foreground(struct tty *t, int g);
