/* Process groups (docs/kernel/signals.md, "Process groups"): a number that processes share, so that one signal
 * reaches all of them, and that says who in a terminal gets its Ctrl-C (kernel/app.c). The number of a group is
 * that of the process that first led it; task_create() does not give it to anybody else while a task still has it,
 * so a group can be joined after its leader has ended. There are no sessions (setsid() makes a group) and no job
 * control (stop, continue).
 *
 * A process moves, signals and hands the terminal only to what descends from it: groups are no way around the
 * rules of who may reach whom. */
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "pgrp.h"

/* A process made by a kernel task that set no group is one of its own */
int pgrp_of(const struct task *t) { return t->pgrp ? t->pgrp : t->id; }

/* Does group g have a member that is `from` or descends from it, running or ended but not waited for?
 * Interrupts masked. */
static bool mine(int g, const struct task *from)
{
    for (int i = 1; i < MAX_TASKS; i++)
        if (tasks[i].state != T_FREE && pgrp_of(&tasks[i]) == g && task_descends(&tasks[i], from)) return true;
    return false;
}

bool pgrp_may_join(int g)
{
    irq_state_t f = arch_irq_save();
    bool ok = g > 0 && g < MAX_TASKS && mine(g, task_home(current_task));
    arch_irq_restore(f);
    return ok;
}

static long sys_setpgid(struct proc *p, const uint64_t *a)
{
    int pid = (int)a[0], g = (int)a[1];
    if (g < 0) return -C3_EINVAL;
    if (!pid) pid = p->pid;
    uint32_t serial = 0;
    if (pid != p->pid && !task_child_serial(pid, &serial)) return -C3_ESRCH;
    if (!g) g = pid;
    irq_state_t f = arch_irq_save();
    long r = 0;
    if (pid != p->pid && tasks[pid].serial != serial) r = -C3_ESRCH;
    else if (g != pid && (g >= MAX_TASKS || !mine(g, task_home(current_task)))) r = -C3_EPERM;
    else tasks[pid].pgrp = (uint8_t)g;
    arch_irq_restore(f);
    return r;
}

static long sys_getpgid(struct proc *p, const uint64_t *a)
{
    int pid = (int)a[0] ? (int)a[0] : p->pid;
    if (pid < 1 || pid >= MAX_TASKS) return -C3_ESRCH;
    irq_state_t f = arch_irq_save();
    const struct task *t = &tasks[pid];
    /* of itself and what descends from it; a system app of any process. Others learn nothing of who is there. */
    bool known = t->state != T_FREE && (t->proc || t->waitable) && (p->is_system || task_descends(t, task_home(current_task)));
    long r = known ? pgrp_of(t) : -C3_ESRCH;
    arch_irq_restore(f);
    return r;
}

/* setsid(): there are no sessions, so a new one is only a new group that the caller leads, as setsid() makes
 * too. A group leader cannot start one (EPERM, as Linux). The terminal stays where it is. */
static long sys_setsid(struct proc *p, const uint64_t *a)
{
    irq_state_t f = arch_irq_save();
    long r = pgrp_of(&tasks[p->pid]) == p->pid ? -C3_EPERM : p->pid;
    if (r > 0) tasks[p->pid].pgrp = (uint8_t)p->pid;
    arch_irq_restore(f);
    return r;
}

/* ---- the terminal ---- */
long pgrp_foreground(struct proc *p, uint64_t arg)
{
    int g = app_tty_foreground(current_task->tty);
    if (g < 0) return -C3_ENOTTY;
    int32_t v = g;
    return copy_to_user(p, arg, &v, sizeof(v)) ? -C3_EFAULT : 0;
}

long pgrp_set_foreground(struct proc *p, uint64_t arg)
{
    int32_t g;
    if (copy_from_user(p, &g, arg, sizeof(g))) return -C3_EFAULT;
    int now = app_tty_foreground(current_task->tty);
    if (now < 0) return -C3_ENOTTY;
    irq_state_t f = arch_irq_save();
    const struct task *self = task_home(current_task);
    /* To a group of its own, and only from one that is its own too, so that what runs beside the foreground does not
     * take it; or from one that has ended. Its number may be another program's by now: only what descends from the
     * terminal's program counts. */
    const struct task *program = &tasks[app_tty_program(current_task->tty)];
    bool ok = g > 0 && g < MAX_TASKS && mine(g, self) && (now == g || mine(now, self) || !mine(now, program));
    if (ok) app_tty_set_foreground(current_task->tty, g);
    arch_irq_restore(f);
    return ok ? 0 : -C3_EPERM;
}

SYSCALL(154, PERM_NONE, sys_setpgid);
SYSCALL(155, PERM_NONE, sys_getpgid);
SYSCALL(157, PERM_NONE, sys_setsid);
